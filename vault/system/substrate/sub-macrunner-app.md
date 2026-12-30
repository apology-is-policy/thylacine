---
id: sub-macrunner-app
type: sub
title: "The Mac app -- the window that shows the guest (macrunner/app)"
parent: moc-substrate
code:
  - macrunner/app/src/main.rs
  - macrunner/app/src/view.rs
  - macrunner/app/src/display.rs
  - macrunner/app/src/folders.rs
  - macrunner/app/src/surfaces.rs
  - macrunner/app/src/keymap.rs
  - macrunner/app/src/caps.rs
  - macrunner/app/src/shortcuts.rs
  - macrunner/app/src/script.rs
  - macrunner/app/test/hour.py
  - macrunner/app/test/headless.sh
  - macrunner/app/test/as_guest.py
audit: hard
guarded-by: []
validated-by: [gate-macrunner-headless, gate-mac-app-hour, prose]
locks: []
hazards: []
abis: []
design: ["docs/MAC-RUNNER.md"]
created: 2026-11-11
updated: 2026-12-29
---
## Purpose

The macOS program a person sees: one window that shows gpu0 and sends the
keyboard and the pointer to the guest. It is the first station of
[[arc-mac-runner]] (`docs/MAC-RUNNER.md` 4.2 and 4.5), a Rust crate
(`thylacine-mac`) on AppKit and Metal through `objc2`, with no window toolkit
between. It starts its own QEMU, hidden in the app's bundle
([[sub-mac-app-machine]]), or attaches to one that runs with
`-display dbus,p2p=on`, which is what `THYLACINE_DISPLAY=app` and `=dbus` give
([[sub-substrate-machine]]).

## Contract

- **`thylacine-mac --boot <build directory>`** starts a machine on that
  directory's images and shows it. `--cpus` (4; 1 to 8), `--memory` in MiB
  (2048), `--silent` (a sound device that plays to nobody), `--gl` (the guest
  draws by OpenGL, on the Mac's graphics chip; off by default,
  `docs/GPU-DESIGN.md` 9.2), `--logs <directory>`
  (`~/Library/Logs/Thylacine`), `--boot-word <word>` (one more for the guest's
  boot arguments, as often as given). It serves the line to the Mac without
  being asked, at `--mac-line`'s path or at one of its own. A test has
  `--print-machine` (QEMU's arguments, one a line, and nothing is started) and
  `--answer <button>` (a sheet's button of that name is pressed two seconds after the
  sheet came up; the first one given for the first sheet, and so on). It needs the
  bundle: the service is found by the app's own. The window's size is told
  before the machine runs; the machine's end and Quit are in
  [[sub-mac-app-machine]].
- **`thylacine-mac --attach <qmp socket>`** connects to QMP, hands QEMU one end
  of a socket pair (`getfd` under the name `thylacine-display`, then
  `add_client` with protocol `@dbus-display`), finds out what the pointer's
  events will reach (whether `gpu0` head 0 is a display of this QEMU, and
  whether the tablet `tab-pci0` is bound to it), and keeps the monitor: the
  keys' and the pointer's events go through it.
  QEMU's monitor serves one client at a time, so that socket serves nobody
  else while the app runs: QEMU takes a second client's connect and does not
  greet it while the app holds the monitor, so a tool pointed at the same
  socket waits out its own timeout and says only that. `tools/run-vm.sh` gives two
  monitors. Its tools default to `build/qmp.sock`, so the app is attached to
  the other, `build/qmp-gate.sock`. The socket's path is used as given,
  so a caller with a long path starts the app in the socket's directory.
- **The window** is 1280x800 points, titled Thylacine, resizable down to
  640x400 points, and goes
  full screen (Control-Command-F). Command-Q quits. Closing the window, by its button or by
  **Close Window** in the menu, puts the machine away and ends the app
  ([[sub-mac-app-machine]]; votes M4, M145); with `--gl` the machine is stopped and stays in memory,
  and a click in the Dock shows the window again and runs it. Where neither can be, it is a Quit,
  and the window stays until the machine has ended.
  Either way everything the guest holds is let go of first, and the releases
  are given up to half a second to reach QEMU.
- **Check for Updates** is in the app's menu when the app has Sparkle in it
  ([[sub-mac-app-machine]]); any other never looks, and a timed run or a test's does not either. While a
  newer version waits for this one's end, closing the window saves nothing: the app asks whether to shut
  down, or the window stays (`Now.update`). The question goes by itself when that version turns out to be
  no good (`update_changed`), so it never asks about what is not so any more.
- **The guest is told the window's size** (`Console.SetUIInfo`): the view's
  size in pixels, and the size in millimetres of a screen that many POINTS
  across at 96 to the inch, so that a guest which takes its scale from pixels
  to the inch finds the Mac's own. It is told as the app attaches, before any
  input is sent, and again a quarter of a second after the view's size, or the
  pixels to a point of the screen it is on, last changed. A size that is the
  last one told is not told again. A view with no size, or with one that is
  not a number, is not told at all: there is nothing true to tell, and the
  rounding would make one pixel and one millimetre of it. QEMU keeps the
  size, answers the guest's next question about its display with it, puts the
  millimetres in the EDID (as whole centimetres only, when the mode is too
  large for a detailed timing: Caveats), and raises the device's display
  event. A guest that
  has not started yet finds it when it first asks; a guest that is running
  takes the event and follows the window ([[sub-tapestryd]]), unless its mode
  is pinned.
- **The picture** is the guest's scanout, letterboxed on black. A whole-number
  scale of one or more is sampled nearest, anything else is filtered. The
  scale is the one that fills the view, unless the whole number below it is
  within one of the picture's own pixels of filling it: then the picture is
  drawn at that whole number, on the view's pixels, and what is left is a bar
  (at most the scale's own number of pixels along the side that limits it).
  That is what a guest's fitted mode needs: a view of 3025x1891 gives a mode
  of 1512x945, drawn at 2 with one column and one row of bar, where filling
  would be a scale of 2.0007 and every pixel filtered. The guest's alpha is
  ignored.
- **What a scanout can be:** one of the eight pixman formats with a byte a
  channel, which are the eight a virtio GPU lets a guest choose (the colours
  in four byte orders, each with alpha or with nothing in the fourth byte); 1
  to 16384 pixels a side; rows a whole number of pixels apart, at least the
  width and at most `i32::MAX` bytes. A mapped one may start anywhere in its
  file (the guest decides where in its resource the frame is), and the file
  must hold the frame up to the last pixel of its last row.
- **A scanout that is none of this is taken, and shown as nothing:** the window
  goes black until the guest sets one that can be shown, and one line says why
  (the first time, and then each time the count doubles). It is not left
  showing the frame before, which is no longer the guest's screen and whose
  size would place the pointer. `ScanoutMap` is answered with an error in one
  case only, a mapping that cannot be made (the file does not hold the frame,
  or `mmap` fails): QEMU answers any error, and any reply slower than a
  second, by never offering its memory to this listener again, and sends
  pixels in its messages from then on.
- **What a rectangle may be:** anything. `Update` and `UpdateMap` are cut to
  the scanout; what falls outside is dropped without an error (QEMU does not
  wait for a reply to either).
- **Keys** go by where they are on the keyboard: the macOS virtual key code to
  QEMU's `qnum` (`keymap.rs`, 119 keys: every key QEMU's own table knows for a
  Mac but `fn`, which has no `qnum`). Two departures from that table, both on
  purpose: the Help position sends Insert, as a PC keyboard labels it; and on
  an ISO keyboard the key left of 1 and the key beside left Shift are
  exchanged, because macOS reports them with each other's codes there. A key
  comes up as the place it went down as, whatever keyboard was typed on in
  between. Modifiers come from `flagsChanged`, each by its own left or right
  bit when the event has one. What a key types is not sent with it: the guest
  reads the Mac's layout from the line's `keymap` ([[sub-mac-app-line]]).
- **Caps Lock** is kept as the Mac's (`caps.rs`). Each key event says whether the
  Mac's lock is on, and the guest lights the keyboard's lamp by its own, which
  QEMU has as `Modifiers` of `org.qemu.Display1.Keyboard`; the connection's proxy
  keeps that up to date. Where the two differ the app presses the key before the
  event's own. For two seconds after a press the lamp may be late, and the state
  the press leads to counts; after that the lamp does, so a press that a starting
  guest did not read is made again. It is then given four seconds, and up to 32,
  so that a guest which is only late is not pressed back and forth. Num Lock's
  lamp says that the guest sets its lamps at all, which a system from before
  2026-12-29 does not: there the presses are counted, one for each turn of the
  Mac's lock. The lamp is part of a saved machine by our
  QEMU's patch 0031. Without it a guest that was saved with its lock on would
  have it turned the wrong way round. The monitor's reader counts the machine's
  resets (QEMU's `RESET` event), and a press from before the last one counts for
  nothing: a guest that hung while somebody typed, and was started anew, has its
  lock off, and with the last press's 32 seconds its first letters were small.
- **The pointer** is absolute: the scanout pixel under the Mac's pointer. It
  goes to the guest through the monitor (`input-send-event`) and not through
  the display connection, as the value a tablet's axis has for that pixel on a
  screen of the scanout's size: the least value the compositor's own division
  brings back to the pixel (`axis`), which is exact for every pixel of every
  screen the app can show. An event is addressed to the display `gpu0`, head
  0. With the tablet bound to that display (`tools/run-vm.sh` binds it under
  `THYLACINE_DISPLAY=app`) a press, a release or a notch reaches the tablet's
  driver as one report with its place. With the tablet bound to nothing QEMU
  hands the place to the tablet and the button to the pointer device whose
  driver came up last, which in a guest of ours is the mouse, and the button
  first. The app asks QEMU at the attach what the tablet is bound to (the
  `display` and `head` of `tab-pci0`, the launcher's name for it). If that is
  not this display, or QEMU has no tablet of that name, the app says so once,
  and from then on a place the guest was not sent yet goes ahead of its
  button in a command of its own, and again with the button. A press before
  its place is then unlikely and not impossible (Caveats). A QEMU for which
  `gpu0` head 0 is no display is found out at the attach too (it refuses an
  event of nothing addressed there), said once, and sent its events
  unaddressed. Over the letterbox bars nothing is the guest's: a move,
  a press and a scroll there send nothing. A release is sent exactly when its
  press was, with its place over the picture and with none off it. QEMU
  refuses the keys and the pointer while its machine is stopped: a place or a
  press it refuses is dropped, and so is the release of a press it refused,
  which the guest never saw. A release it refuses is kept and goes to the guest
  as soon as the machine runs again, and nothing goes ahead of it. Buttons:
  left, middle, right and the two side buttons (the view counts them in
  QEMU's numbers 0, 1, 2, 5, 6); any other button sends nothing. The wheel:
  one notch per wheel event, and one per ten points of trackpad scroll, at
  most eight an event. A notch is the wheel's button going down, with the
  place it was made over, because a window that is not active is still
  scrolled and is sent no moves.
- **The guest's pointer** is not in the scanout: the guest gives QEMU an image
  and a hot spot (`CursorDefine`) and says whether it shows one (`MouseSet`).
  While the window has the keys and the Mac's pointer is over the picture, it
  wears that image, or nothing when the guest hides its own. An image pixel
  takes the room a guest pixel has in the view, up to a pointer of 256 points
  a side: a guest whose screen is magnified further than that gets a pointer
  that is not. A guest that never defines a pointer leaves the Mac's arrow as
  it is. The image is 1 to 256 pixels a side and exactly its bytes, its
  colours already multiplied by its alpha; one that is not an image leaves the
  last pointer standing.
- **A captured pointer** (View > Capture Pointer, Control-Command-G, and the
  same again to give it back; `docs/MAC-RUNNER.md` 4.2). While it is captured
  the Mac's pointer is hidden and held over the middle of the picture, and
  each of its moves goes to the guest's MOUSE as motion: the points AppKit
  says the pointer would have gone, with the Mac's acceleration, as the guest
  pixels they are in the view, whole ones, with what is left of a pixel kept
  for the next move. A button and a notch go to the mouse too, with no place,
  and every press counts, wherever the Mac takes its pointer to be. A button
  comes up on the device it went down on, however the pointer is sent by
  then. The guest's own pointer is drawn in the picture: the image it
  defined, its hot spot on the place the guest says it has it (`MouseSet`),
  and nothing of it on the bars. The app gives the pointer back by itself
  wherever it lets go of the keys (below), and the Mac's pointer is then put
  where the guest's is. It also gives the pointer back, and keeps the keys,
  when its window moves, changes size, changes screen, or enters or leaves
  full screen: the Mac's pointer is held at a point of the screen, and a
  window that has moved may no longer be under it. Only a window that has
  the keys holds the Mac's pointer; one that does not sends a captured
  pointer's events all the same (a test's case). A capture that cannot hold
  the Mac's pointer (the view is on no screen, or Core Graphics refuses to
  move or to hold the pointer) is not made, and the app says why. The
  window's title says how to get the pointer back.
- **An event made before the pointer changed hands** and taken after is not
  read as one made after. For the five seconds before a capture or a
  give-back: a move is dropped, and a press or a notch is sent with no
  place. (A move made captured says where the Mac's pointer was held, and
  one made free is no motion of a captured pointer.)
- **Everything the guest holds is let go of** (a captured pointer is given
  back, then keys, then buttons) when the
  window stops being the key window, when the application stops being active,
  when a menu opens, and when the app quits. A modifier whose release the app
  never saw is let go of at the next event of any kind (a key, a click, a
  move, a scroll) whose flags show it up.
- **The Folders menu**, there when the line to the Mac is served
  ([[sub-mac-app-line]]), changes what the guest finds in `/mnt/mac/folders`
  while it runs. Share a Folder asks for one in a sheet; the guest may read
  and change it. Each shared folder is a submenu, with its path as the tip:
  Read Only, and Stop Sharing. A folder has its own name there, or the first
  free one of `name-2`, `name-3` and on; a `/`, `=`, line end or NUL in it
  becomes `-`. The same path is not shared twice.
- **What a person shares is kept** when the system is their own
  ([[sub-mac-app-machine]]): the file `folders` beside it, a line for each: its
  volume's UUID or `-`, and the folder as `--share` takes it. It is written anew
  at every change (another file, synced and renamed). When a change that takes
  something away cannot be written, the old file is removed, and the write is
  tried again as the app ends. A new file that has the old one's place stays,
  also when the directory cannot be flushed: the person is told that a loss of
  power may undo the change. A line that is wrong costs that folder, is said in
  a sheet at the start (`Folders::all_taken`), and stays in the file; the others
  are shared. One whose first word is no volume is wrong: without it any disk of
  that name would do. A path that is there and may not be opened is kept as where
  it leads now, and no link in it is followed later. A path that cannot be a line of text is shared for this run, and the
  person is told that it will not be remembered. A folder from `--share` is
  this run's alone and is not written there.
- **What a start has to tell** is one sheet (`view::began`): that a machine that was put away could not go on, that the
  system could not be updated, or both. The usual start after an update of the app can have both, and a second sheet takes the first away.
- **The System menu**, there when the machine is a person's own system
  ([[sub-mac-app-machine]]), is filled as it opens (`menuNeedsUpdate:`), for the room that a
  system takes changes with each start. AppKit asks for that only then, and not at `update`, so a test's choice (`--choose`) fills it first. It says when the system was made and with which
  version of the app it came. Then it has, where each has a sense: Go Back to Before the
  Update of a date; Update to This Version's System, for a system that is behind the app, as after a
  way back; Change to the System of a date, for each that is kept; Start With an Empty
  System; and Remove, for the copy from before the update and for each that is kept, with the
  room that gives back. A change is asked about first; what would refuse it is found out before
  the guest is shut down for it. A removal shuts nothing down, and Cancel is its first button. No question is put
  over another one, and none about a system while a machine is read or on its way down (`may_change`).
  `menuHasKeyEquivalent:` answers no, or AppKit would have the menu filled at every key with Command.
- **An update of the system is seen and not asked about** (vote M150): the small window with a bar as at a first run, and
  then the title "Thylacine -- starting its new version" (`name_window`) until the guest asks for a name. A start after one in
  which no guest did asks before there is a window: Go Back, Try Again, Quit (`goes_back`, `ask_first`).
- **The click that activates the window is not sent** to the guest (AppKit's
  `acceptsFirstMouse:` default).
- **A test's arguments** (`view::Options`): `--stats`, `--no-activate`,
  `--exit-after <s>`, `--dump <ppm>` (and, beside it, `<name>-pointer.ppm`:
  what AppKit draws of the pointer over mid-grey), `--script <pipe>` (what to
  do, a line at a time and in the time in which the lines come, `script.rs`: a
  key down or up, a modifier, the pointer on a pixel of the guest's, the size
  of the window's content, a picture now. All of it goes to the
  view itself, the pointer's events because a window that is not key keeps a
  click for itself, and the keys because a chord of the guest's may be one of
  macOS's: neither AppKit nor macOS hears of them, no menu is asked, one that
  the person at the Mac has open does not take them, and
  Shift-Command-Q closes a tile and logs nobody out), `--scripted-input`,
  `--resize-to <w>x<h>` (one second in, the window's content is set to that
  many points, in three steps), `--scripted-bar` (one second in, the content
  is set a point larger each way than the scanout has pixels; half a second
  later, right clicks on the two bars and on the picture's pixels beside
  them), `--scripted-capture` (one second in, in a window that is not key, so
  that the Mac's pointer is left alone: a pointer defined and placed as a
  guest would; a move made, the pointer captured, and that move handed over;
  a move, a left press, a move, the release, a notch, a right press; a move,
  a left press and a notch made, the pointer given back, the right release,
  and those three handed over; the left release, a left click; the pointer
  captured and the window moved by a point; a left click; and the pointer
  captured again. The moves and notches are events Core Graphics made, with
  the motion written into them and stamped by the script, and the script
  says the motion AppKit read back from them, the view's points to a guest
  pixel, whether the Mac's pointer was held, and whether the pointer was
  given back when the window moved), `--scripted-captured-click
  <x>,<y>,<dx>,<dy>` (the captured pointer's script for a guest that is
  running, paced as the click script is and for its reason: one second in
  the pointer goes to that guest pixel as the tablet's; half a second later
  it is captured and moved that many guest pixels, in the whole points they
  are at the view's scale; half a second later a left click, which lands
  wherever the guest then has its pointer; the pointer stays captured, so
  `--dump` has the guest's own pointer in it), `--scripted-click <x>,<y>` (the pointer script for a guest that is
  running, with no keys in it: one second in the pointer goes to the middle
  of the picture, half a second later a left click on that guest pixel, half
  a second later the pointer to the last pixel; a step is said as the pixel
  it meant only if that is the pixel the view sent for it, and otherwise as
  what it meant and what was sent; the steps are apart because a compositor
  says where its pointer is once a frame); `THYLACINE_NO_MAP=1`, which stops
  the listener advertising `Unix.Map`; `THYLACINE_NO_SURFACE=1`, which does the
  same for the surfaces of OpenGL's frames; and `THYLACINE_ECHO_POINTER=1`, which
  prints each place QEMU gives for the guest's pointer (`MouseSet`), for a
  test that wants to see where an event landed. A thread of its own prints
  them, so that a reader of the app's output that stalls holds up no frame;
  a place given as the app leaves can go unprinted.

## Mechanism

**Four threads.** The main thread has AppKit, Metal and the display link. A
`display` thread owns both D-Bus connections (the one the app calls QEMU on,
and the one QEMU calls the listener on) and stays in `zbus::block_on` until
one side closes them. An `input` thread talks to QEMU an event at a time, each
answered before the next is sent: the window's size is a call on the display
connection, and a key, a position, a button or a notch is one command on the
monitor (a run of positions is sent as its last). One thread sends them all,
so QEMU takes keys and the pointer in the order they happened. A `monitor`
thread (`listen`) reads all QEMU says there, from the greeting to the end: the
answers it hands to whoever asked, the reason of a `SHUTDOWN` it keeps, a
`STOP` after a write that failed is told as a pause, and a `RESUME` is an event
for the input thread (`Input::Runs`). The machine is told to run in two ways: `Input::Run` starts it and takes a
`saved::Free`, the word that no saved memory waits beside its disks; `Input::Continue` has one that stopped go on, and
is refused once the memory is out (`Hands.away`). To put it away (`Input::PutAway`) the thread lets go of what is
held, sends `stop`, and asks `query-status`: a machine that is not `paused` then had stopped for a reason of its own. It reads whether or not a command is
asked, because QEMU keeps what is not read without a bound, and a guest that
starts over and over decides how much that is. A guest of ours does not
keep that order between devices: Lictor drains its input devices one after
another each pass (`usr/lictor/src/backend/seat.rs`), and the compositor
takes the keyboard's events, then the tablet's, then the mouse's
(`usr/tapestryd/src/main.rs`), so a key and a click that arrive in one pass
are taken key first.

**Why the pointer goes over the monitor.** QEMU's display connection gives a
console one pointer mode (`ui/input.c`, `qemu_input_is_absolute`): that of the
pointer device bound to the console, and with none bound that of the one whose
driver reached DRIVER_OK last. It refuses `SetAbsPosition` in the one ("Mouse
is not absolute") and `RelMotion` in the other. Lictor brings up the keyboard,
the tablet and then the mouse, so on a machine with the tablet bound to
nothing, which every launcher of ours made until 2026-11-12, each position
the app sent was refused: the app's pointer did nothing in a live guest, and
no test had tried it (the window's test had a QEMU with a tablet and no
mouse, and read a trace line QEMU writes before it decides). Binding the
tablet to the display makes its console absolute whatever came up last, and
would by itself have cured the refusal; it also rules relative motion out on
that connection for good. The monitor's `input-send-event` takes a position
and relative motion alike, at any time. It also takes the axis value as given,
where the display connection makes one of a pixel as `x * 0x7fff / width`,
which the compositor's `ax * (W - 1) / 32767` brings back a pixel short
nearly everywhere (10 of 1280 as 9, the last column as 1277: OPEN-BUGS
2026-11-12T08:49Z, a defect of every QEMU frontend against that line). And
what one command holds reaches a tablet bound to the display as one report:
its driver cannot see a press before the move to its place, and a report QEMU
has no room for (it drops a whole one) takes the press with its place, where
two commands could lose the place and keep the press. That is the bound
machine's alone. With the tablet bound to nothing the one command is two
reports on two devices, and QEMU hands each device its report in the order
the drivers came up in, last first: the mouse's button, then the tablet's
place (seen in QEMU's trace of its queues, 10.0.2 and 11.1.3). Nothing
orders two devices for a guest. The launcher binds the tablet; and where the
app finds it is not bound (`tablet_bound`, at the attach) it sends a place
the guest was not sent yet in a command of its own, then the place again
with the button (`Hands::with_place`). The guest then has a round trip
through QEMU's monitor to take the place in before the button's report
exists, where the two reports of one command are handed over in one pass of
QEMU's input layer. The place stays in the second command for a tablet that
is bound and was not found to be (one with another name): there the press
is still one report with its place. `axis` is exact only against that one line
of the compositor, `pointer::place` in `usr/tapestryd/src/pointer.rs`. A unit
test reads it there, and the call in `main.rs` that places both axes with it,
and fails when either is no longer there. It read `main.rs` alone until
2026-11-14, and failed unseen for a day after 39d8ca95b moved the line.

**A release QEMU refuses.** QEMU refuses `input-send-event` for a machine
that is stopped (`ui/input.c`, "VM not running"), and by then the view has
counted the button or the key as let go of. So the input thread keeps an
account of its own (`Hands`): the buttons and the keys the guest holds, which
are those whose press QEMU took and whose release it has not, and the
releases QEMU refused, oldest first, a button's with the place it had. A
press QEMU refuses is forgotten, and its release is not sent when it comes. A
refused release is owed. Before every key and every event of the pointer's
the owed releases are tried again, and while QEMU refuses one the event is
not sent (it is counted as refused, with QEMU's reason): nothing reaches the
guest ahead of a release that happened before it. They are tried before a
size too, when the app waits for its input to have been sent (quit), after
the app's own `cont`, and when QEMU says that the machine runs again.

**Why the keys go over the monitor too.** The display connection takes
`Keyboard.Release` at any time, and QEMU drops it without a word while the
machine is stopped (`qemu_input_event_send`); it also counts the key as up from
then on, and filters a second release (`ui/kbd-state.c`). So a key let go of
during a pause stayed down in the guest, and nothing the app could send on that
connection but a new press would have lifted it. The monitor refuses the
event, which is what the account rests on. What is lost by it: QEMU lifts the
keys a display client held when that client goes, and knows of none now, so
an app that is killed leaves its keys down in a machine somebody else started.

**The captured pointer.** Its motion is the guest's mouse's, and with a tablet
bound to the display QEMU has one way to hand a mouse anything: an
`input-send-event` addressed to no display. Asked of QEMU 10.0.2 and 11.1.3
with no guest, the devices' own reports read back through qtest (2026-11-12):
motion reaches the mouse whether or not the command names the display; a
button named for the display goes to the tablet bound to it, and one named
for none to the pointer device bound to no display whose driver came up last,
which in a guest of ours is the mouse; an axis value of zero is handed on as
an event, so an axis that did not move is left out; a wheel button's release
makes a key no driver expects, as on the tablet. So a captured pointer's
commands carry no address (`mouse_event`), and a button is a command of its
own. `Pointing` keeps, for each button the guest holds, the device its press
went to, and sends the release there: a button held when the pointer is given
back comes up on the mouse. Motion from the mouse takes the guest's pointer
away from the place the tablet last gave, so after it that place counts as
not sent, and goes ahead of its button again on a machine whose tablet is
bound to nothing. Motion waiting behind a slow QEMU is sent as its sum
(`next_input`); an event of any other kind ends the run, so no motion moves
across a button. The view makes guest pixels of points (`guest_motion`) and
keeps the remainder, so that slow motion is not lost; the remainder is
dropped when the pointer is captured and when it is given back.

The Mac's side (`seize`) puts the pointer over the middle of the picture
(of the view, before there is one), so that a click is this view's whatever
the pointer was over, calls `CGAssociateMouseAndMouseCursorPosition(false)`
and hides it. If the view is on no screen, or Core Graphics refuses either
call, nothing stays held or
hidden, the app says why on its standard error, and `capture` leaves the
pointer free. The move that follows the jump has the jump in its motion and
is not sent (`skip`, cleared at every capture, so that it cannot outlive
the one it was set for). Giving back (`give_back`) needs no window and
cannot fail part of the way: it puts the pointer on the guest's place when
there is a picture on a screen, associates it again, which also ends the
moment for which the system holds a pointer still after a jump, and unhides
it. The jump in the next move and the held moment were read in GLFW's
source and in SDL2's (`SDL_cocoamouse.m`, `Cocoa_HandleMouseWarp`) and have
not run (Caveats).

**An event made before a change of hands.** The Mac queues events, and one
made under one state can be taken under the other: a move made free and
taken captured is no motion of a captured pointer, and a move made captured
and taken free says where the pointer was held, not where the person has
it. The view keeps when the pointer last changed hands (`turned`, on
`NSProcessInfo.systemUptime`) and reads each pointer event's own time
(`NSEvent.timestamp`): one made in the five seconds before the change is
stale (`stale`, `stale_at`). A stale move is dropped. A stale press or
notch is the person's all the same and is sent, with no place, so that it
lands where the guest has its pointer.

Apple says a real event is stamped on that clock, and nothing here can
show it, so the rule does not stand on it. Every pointer event the view
asks about is measured against the clock when it is taken, and the least
any was behind of late is kept (`Lag`): the least over the span being
filled and the one before it. A span is five seconds (`LAG_SPAN`) and
begins with an event, so a time with no events ends none. On one clock
that least is the promptest delivery of late, and while it is between
nothing and `LAG_MOST` (50 ms) the two times are compared as they are. A
least that is negative, or longer than that, is the distance between two
clocks, an event not being taken before it is made, and the change of
hands is read on the events' clock by it. Three limits follow. With two
clocks, an event made within the promptest delivery of the change is not
told as stale: the distance cannot be had without that wait in it. An
events' clock that is behind by 50 ms or less is taken for a wait, so live
events are taken for stale ones for that long after a change. And the
least is of late and not of the view's life. Kept for good, it would be
one event's to spoil: an event stamped ahead of its clock would be the
least from then on, and after every change of hands the live events of
that long would be taken for stale ones. Of late, such an event is the
least for its own span and the next. The cost is that a least is forgotten
when the span after its own has had nothing as prompt in it, and a slow
event is then taken for a distance until a prompt one comes. An event that
was only made says zero; it is never stale and is not measured. `--stats`
says the least there has ever been (`Lag::ever`) on each of its lines, once
a pointer event has been asked about, which is how an event stamped ahead
would be heard of.

What is shown: the rule, over events made and taken at given times on
clocks nothing, half a second, three seconds and a day apart either way
(`an_old_event_is_told_whatever_clock_events_are_stamped_on`); that an
event two seconds ahead of its clock is the least for two spans and no
longer, that the least outlasts an hour with no events, and what each
costs (`the_least_lag_is_of_late_and_outlasts_a_time_with_no_events`); and that
Core Graphics stamps an event when it is posted, and one that is only made
says zero, while a script stamps its own (`stamp`) and what it stamps reads
back as seconds on that clock (a unit test pins both). What a real event's
stamp is against that clock is not shown: no run with `--stats` and a
person's event has been read.

**A window that moves.** The Mac's pointer is held at a point of the
screen, and nothing moves it while it is held. The window's delegate ends a
capture when the window has moved, changed size or changed screen, and when
it is about to enter or leave full screen (`give_pointer_back`); QEMU's own
window lets go on leaving full screen (`qemu-11.1:ui/cocoa.m:1258-1262`).
The keys are kept: the window is still where they go. Holding the pointer
again over the picture's new place was weighed and not taken
(`docs/MAC-RUNNER.md` 4.2).

The guest's pointer is drawn in the picture's own pass, after the picture,
by a second pipeline that blends a colour already multiplied by its alpha,
with the scissor set to the picture. A colour stronger than its alpha, which
such an image cannot hold, is cut to the alpha first (`Pointer::cut`), so a
clear pixel adds nothing. `frame` and the end of a timed run bring what is
drawn up to date by one rule (`draw_pointer`): a captured pointer that the
guest shows is drawn where the guest last said it has it.

**Why the D-Bus thread does nothing else.** QEMU's main loop calls the listener
synchronously (`ui/dbus-listener.c`: the proxies are made with
`*_proxy_new_sync`, `ScanoutMap` is `call_scanout_map_sync`), so a listener
that is not being served stalls the whole VM. Measured without a guest: 5019 ms
to the first frame when the thread that built the connections slept, 1.3 ms
with it parked in `block_on`. Input has its own thread for the mirror reason:
the window's thread must never wait for QEMU. Both interfaces are served with
`spawn = false`, so one call is finished before the next is looked at: a
scanout and the updates to it only mean something in the order QEMU sent them.

**The scanout arrives one of three ways.** `Listener.Unix.Map.ScanoutMap(fd,
offset, width, height, stride, format)`: the app checks the geometry, checks
with `fstat` that the file holds the frame (`offset + (height - 1) * stride +
4 * width` bytes: the last row has no padding to count, which a frame at the
end of its resource does not have), and maps it read-only and shared from the
page the offset is in. Or, when the listener's `Interfaces` property does not
name `Unix.Map` or a map was refused, `Listener.Scanout` and `Update` carry
the pixels and the app keeps its own copy. `UpdateMap` and `Update` name a
damaged rectangle; it is cut to the surface, unioned into one pending rectangle
and a `dirty` flag is set. An `Update` whose pixels are in another byte order
than the scanout's is not copied in.

**The third is a surface**, for a frame that OpenGL drew in a machine of the
app's own. The helper sends each IOSurface once, over XPC, with its number
([[sub-mac-app-machine]]); `Listener.Darwin.IOSurface.ScanoutIOSurface(id,
width, height)` then says that a finished frame is in one, and QEMU leaves that
surface alone until the signal `ReleaseIOSurface(id)`. The two ways are not
ordered against each other, so a frame waits for its surface, half a second at
most: QEMU waits a second for the answer to `ScanoutMap`, which may be behind
it. A `Frame` stands for the turn: it gives its surface back when it is dropped,
and its holders are the scanout, the renderer, and each command buffer that
reads it, until Metal says that is done. Every path out of the call goes
through a `Frame` or gives the number back by hand, because with all three
surfaces away the guest's drawing stops. A frame that is replaced before a tick
drew it goes back then, so a window that is hidden, which has no ticks, stops
nobody. With each surface the helper says the first number still in use, and
the app lets go of those below it: a guest decides how often its size changes,
and sizes alone do not tell an old surface from a new one of the same size.

**A frame.** Both the upload and the presentation run from a display-link
tick. With the flag set, the main thread uploads the pending rectangle into a
`BGRA8Unorm` texture (`replaceRegion`, straight from QEMU's memory or from the
copy, `stride` bytes a row). The texture is made for the scanout's byte order:
its swizzle says which stored byte each colour is read from, so the bytes are
never rearranged. A frame on a surface is not copied: the texture is the
surface's own, made once for each. It then draws one triangle that covers the target through
a letterboxed viewport, and presents through a `CAMetalLayer` tagged sRGB. If
the layer has no drawable to give, the frame stays owed and the next tick tries
again. A display link does not tick while the display sleeps (0 ticks in 4 s
with `CGDisplayIsAsleep` true), so nothing that must happen regardless may
hang off it: a test's deadline has its own timer.

**Where the picture is.** One function, `fit`, places a picture in an area
of pixels, from the top left, as a rectangle of whole pixels inside the area.
At a whole scale that is the picture's size times the scale, the odd pixel of
a bar going to the right and the bottom. Filled, the side that bounds the
scale takes all of the area's and the other the nearest whole number of
pixels. The drawing takes the rectangle as its viewport. The pointer takes it
through `place`, which finds it in the drawable's pixels, as the drawing
does, and gives it in points from the bottom left, as AppKit counts;
`guest_pixel` then maps a point of it to a scanout pixel, each way by the
rectangle's extent over the scanout's, which is what the drawing stretches
the picture by. Until 2026-11-12 the pointer's place was found in points on
its own, which agreed with the drawing only while both filled the view; and
a filled place was not whole pixels: the drawing floored and rounded it and
the pointer did not, so that an edge pixel could be drawn and send nothing,
or be a bar and send a click, and a product a hair over the area's side (480
times 1000/480) put the picture a pixel outside it (audit round 1, F1 and
F2). The whole scale's test is made on products of whole numbers (`w * t <=
k * (t + 1) * tw || h * t <= k * (t + 1) * th`, t the picture's longer
side), so no rounding decides it. It goes by distance alone: a mode pinned in
the guest is drawn whole too where the view comes that close to a multiple of
it. A position is
mapped against the texture, which is what is on the glass: the texture for a
new scanout replaces the old one only once that scanout is known to be the
current one still.

**The size the guest is told.** `UiInfo::of` takes the view's points and the
window's pixels to a point. The pixels come from `pixels`, the one rule the
drawable's size also comes from, so a guest frame of the size told is drawn a
pixel to a pixel (a whole-number scale of one, sampled nearest). The
millimetres are the points times 25.4 over 96, rounded, at least one. The
guest's rule for a scale (`libhalcyon::scale::scale_pct`: for each side, pixels
to the inch over 96 to the nearest quarter, held to 100..200; then the smaller
of the two) gives 200% on a screen with two pixels to a point and 100% on one
with one. The unit test for it compiles the guest's own source in
(`usr/lib/libhalcyon/src/scale.rs`: `parse_edid_mm` reads the size, `scale_pct`
takes the scale) and puts between the app and it a model of the two ways
QEMU's EDID carries a size. It tries every pair of sides from 22 points to two
metres, at one and at two pixels to a point; a side under a centimetre only
against one of no more than 640 points. For 266 of those views the size told
is 16 by 9 or 16 by 10, in millimetres, in centimetres or in tens of them,
which the guest reads as an aspect ratio written where the size goes and so
as no size, and its scale is 100 then (`aspect_as_size`, 2026-11-12). The test
counts them and holds each to a view the window cannot be: under 640 by 400
points, or 160 cm wide. The guest's source is compiled into this test, so a
change to `scale.rs` is not done until this crate's `cargo test` has run; that
guard went in without it, and this test was red for two commits. Since
2026-11-14 `tools/test-rust.sh` runs this crate's tests on a Mac (its `OUTSIDE`
list), after the axis pin stood red unseen for a day. Under 22 points the rounding of the
millimetres is too much of the side (21 points at two pixels to a point read
175%), and Caveats has the strip. With a guest, `docs/MAC-RUNNER.md` M-3:
2560x1600 told, 200% taken. The telling is an
entry in the input queue (`Input::Size`), so the window's thread does not wait
for QEMU and the size is in order with the keys. `setFrameSize:` and
`viewDidChangeBackingProperties` each put back a one-shot timer (`SETTLE`); when
it runs out the view's size is told if it is not the last one told. The timer
is in the run loop's ordinary mode, and AppKit runs a drag of the window's edge
in another, so a drag should be told where it ends; no test drags.

What QEMU does with it, read in 11.1.3 (`ui/console.c`, `qemu_console_set_ui_info`;
`hw/display/virtio-gpu-base.c`, `virtio_gpu_ui_info`): it drops a repeat of the
same size, so after a load, which brings the device's old state back, a size with one bit of a millimetre changed goes
ahead of the right one (`UiInfo::another`); and otherwise a timer on the real-time clock, which runs while the
machine does not, hands the size to the device. The device overwrites the size
its `xres` and `yres` properties seeded, answers `GET_DISPLAY_INFO` and
`GET_EDID` from it, and raises `VIRTIO_GPU_EVENT_DISPLAY`. Measured with no
guest by the size leg, on 10.0.2 and 11.1.3 and against a QEMU that is paused:
the device's two answers and the event. That QEMU drops a repeat is read only;
the leg cannot see it, because the app sends none. The offsets (the app sends
0, 0) are not in QEMU's answer to a guest at all.

**Keys the guest holds.** `keymap::Held` maps each key code that is down to
the place it was sent as, and decides everything: a key-up for a code not in
it sends nothing, and a key-up for one that is sends the place that went down
(the place of two codes depends on the keyboard last typed on, and that can
change while a key is held). Buttons have a set of the same kind.

**Modifiers.** `flagsChanged` names the key and gives the flags. The flags
carry the keyboard driver's own bit for each of the eight modifier keys
(`NX_DEVICE*KEYMASK`) below the bit AppKit names for the pair, and the key's
own bit says whether it is down. An event made without those bits has only
the pair's, which stays set while the twin is down, so there a change to a
key that was down is taken as its release, and a change to one the guest does
not hold as a press. That last is a guess while the twin holds the bit
(Caveats). Every event, of any kind, also
says which pairs are down; a modifier the guest holds whose pair the event
shows up was released where the view could not see it, and is released in the
guest before the event's own key or button is sent.

**The key-up AppKit keeps.** `NSApplication` does not deliver a key-up while
Command is held. The guest saw the key go down, so the app's `NSApplication`
subclass hands that key-up to the event's window. Without it, Command-D
reached QEMU as press 219, press 32, release 219: D stays held in the guest.

**A key with Command.** Command is the guest's Super, and Halcyon's chords are
Super's. The app's `sendEvent:` takes such a key before AppKit has it, as long
as the view has the keys (`GuestView::command_key`): a key with Command, or
with Shift and Command, goes to a menu of the app's if one has it, and to the
guest if none has. Later is too late: AppKit asks the views about most of
them (`performKeyEquivalent:`), Command-` among them, which is the next window
if none takes it; Shift-Command-Q is Log Out and no view is asked (measured on
macOS 15.8 and 26.7).
With Shift a menu is asked only if an item of its has that key with Shift, as a
person can give one in System Settings: `NSMenu` goes by the letter, and a
layout that gives a small q with Shift and Command would make closing a tile
the app's Quit. A repeat of a key with Command is not sent: a virtio keyboard
has no word for a repeat, and a system from before 2026-12-28 takes it for another
press, so that Shift-Command-Q held for a second closes tile after tile there. (A
later one reads it as a repeat, [[sub-lictor]].) A Command or a
Shift that the event says is down and that the guest does not hold went down
where the view could not see it, and is pressed first; without it the guest
would type the letter. While a menu is open the keys are the menu's: it has them
before `sendEvent:`, and what it lets go by (the run loop tracks events then) the view
does not send. Shift-Command-Q closes the menu then and is macOS's Log Out (macOS
15.8 and 26.7). With no menu open Log Out's own chord ends in `sendEvent:` while a
window shows a guest, whichever window has the keys: a question that comes up over the
guest has them, and the person who was closing tiles is not asked to log out. With
Control or Option as well a key goes the way AppKit has for it, which keeps
Lock Screen and Force Quit macOS's. What macOS takes before any app hears of
it, Command-Tab, Command-Space and Shift-Command-3 to 5, does not come this way.

**The Mac's own shortcuts** (`shortcuts.rs`). View > Send Mac Shortcuts to Thylacine, off
at first, has macOS leave those alone, and then they come as every other key does. The
call for it is private (`CGSSetGlobalHotKeyOperatingMode`; SDL makes it too): it is looked
up by name, and where macOS has none the item is grey. What it sets holds for the WHOLE
Mac and not for the app in front (measured: with it in force and Finder in front,
Command-Space does nothing at all). So `Shortcuts` asks macOS only while the switch is on
AND the window has the keys: `windowDidBecomeKey:`, `windowDidResignKey:` and the switch
itself end in `settle`, which calls only where the answer changes, and remembers what
macOS agreed to (`Told::left`). The mode is the one that spares the shortcuts for
accessibility. An app whose main thread hangs does not hear that it has lost the keys, and
the Mac would be without its shortcuts in every app. So while macOS leaves them alone a
thread, `watch`, has the main queue call `settle` once a second, and when no sign has come
for 3 s it takes the call back itself (`Told::look`). The questions that waited in the
queue are answered when the main thread goes on, and the first of them asks macOS anew if
the window still has the keys. The same question each second is what tries again when macOS
refused to take them back: a window hears only once that it lost the keys. A process that
is stopped whole has its watch stopped too, and is not covered. An app that is killed
needs no clean-up: macOS has its shortcuts back by itself (measured). The choice is an
empty file, `shortcuts`, beside `folders`; one that cannot be kept holds for this run, and
the person is told so.

**A menu.** While a menu is open AppKit gives the key events to the menu, the
releases with them, and the window stays the key window throughout. So the
app observes `NSMenuDidBeginTrackingNotification` and lets go of everything
then. A modifier still down when the menu closes is not pressed again in the
guest by itself, only with the next key that has it (above): the same rule as
after any loss of the keys, and the one that keeps a
Command-Tab into the window from reaching the guest as a Super key. An
ordinary key still down is pressed again by its own repeats.

**Quit.** `GuestView::part` lets go of everything and then waits,
for half a second at most, until the input thread has handed QEMU what was
queued (`Input::Sync`, answered in its turn). QEMU lifts the keys itself when
a display client goes away (`ui/dbus-console.c`), and not the buttons; and an
app that is killed runs none of this.

**Close.** `Leaving::Saving` stands from the moment the window goes until the state is on the disk. The
input thread has QEMU stop, take the socket and write (`Input::PutAway`; `TakeOut` is the way back,
before the first `Run`), and tells the main thread, which ends the machine only when the page is
durable. A Quit that comes meanwhile waits for that. After 20 s the window comes back with a question,
whose sheet does not keep AppKit from ending the app: the state may be there before the answer is.

**The pointer the Mac wears.** The display thread keeps the last image and
whether the guest shows it. On a tick, if either changed or the view's scale
did, the main thread makes an `NSCursor` (an `NSBitmapImageRep` of the image
with red and blue exchanged and its alpha taken as multiplied in, sized in
points so that one image pixel covers one guest pixel on the glass, up to the
bound in the Contract) and invalidates the view's cursor rectangles, so that
AppKit asks for them again: one, the picture, with that cursor, or none when
there is no picture or no pointer to wear. Cursor rectangles belong to the key
window, so a window without the keys shows the Mac's arrow. The guest's own
position for its pointer is not used: the guest moves it to the positions it
is sent, so the Mac's pointer is already there, without the lag of the round
trip.

The alpha is multiplied in because Lictor rasterises the pointer so
(`usr/lib/libhalcyon/src/cursor.rs`, `raster`). QEMU copies the resource's
bytes and its D-Bus interface says only "ARGB, 32 bits per pixel"; QEMU's own
Cocoa display reads the same bytes the other way (`kCGImageAlphaFirst`), which
darkens a soft edge. A colour stronger than its alpha, which such an image
cannot hold, is cut to the alpha before AppKit sees it.

## Data structures

`display::Shared` (one mutex): the current `Scanout` (`Pixels::Mapped(Arc<Region>)`,
`Pixels::Owned(Vec<u8>)` or `Pixels::Surface(Arc<Frame>)`, width, height, stride, its byte `Order`, and a
serial that changes with every scanout the guest sets), the pending damage rectangle, the guest's
`Pointer`, whether it is shown and where the guest last said it has it, and two counters. `Region` is a mapping
(its base, its length, and where in it the frame starts) and unmaps on drop.
`surfaces::Surfaces` (its own mutex and condition) is one machine's surfaces by
number and the first number in use. `view::Renderer` holds the Metal objects, the texture and the size and byte
order it was made for, the `Frame` it shows if it is a surface's, the textures of
the surfaces it has seen (those nobody else holds are dropped when another is
made), and the guest's pointer as the pass draws it (`Drawn`); `view::Worn` the `NSCursor` and what it was made from;
`keymap::Held` the keys that are down. `display::Hands`, the input
thread's alone, is the monitor and what the attach found out (whether events
are addressed to the display, whether the tablet is bound to it), whether
the pointer is captured, the buttons the guest holds, each with the device
its press went to, the keys it holds, the releases it is owed, and the place QEMU last took
while the guest's pointer is still there. The view keeps whether the pointer
is captured, whether the Mac's is held, when it last changed hands, whether
the next move is the jump's, and the part of a guest pixel of its motion
not sent yet.
`folders::Folders` is what the line shares (`interop::Shares`), the file it is
kept in, if there is one, and the names that came from `--share`; the menu is
made anew from it at every change.
`display::UiInfo` is a size as the
guest is told it (millimetres and pixels); the view keeps the last one told,
how many were, and the timer that waits for the size to stand.

## Concurrency

- The mutex is taken by the display thread (every listener method) and by the
  main thread (the upload, the pointer). A texture for a new scanout is made
  with the lock RELEASED, and installed only if the scanout's serial is still
  the same after: QEMU waits on the display thread inside `ScanoutMap` for a
  second at most and then stops sharing its memory, and what an allocation
  costs is kept out of that wait (the cost itself is not measured). If the
  guest set another scanout meanwhile, the old texture stays on the glass and
  the next tick starts again. A mapped scanout is copied to the texture outside the lock too,
  through the main thread's own reference to the mapping, so a scanout
  replaced meanwhile keeps its memory until the copy ends. A copy the app owns
  is read under the lock.
- QEMU writes the shared memory while the app reads it. A frame can therefore
  be torn across an update; the damage that follows repaints it. The app reads
  that memory only through a raw pointer given to Metal, never through a Rust
  reference.
- A frame is presented without waiting for the GPU, and the next upload writes
  the same texture. A frame still being drawn can show part of the next one's
  pixels; the next frame is whole. A frame on a surface has neither fault: it is
  whole when it is told, and nobody draws there until it is given back.
- A `Frame` is dropped on whichever thread lets go last, one of Metal's among
  them. It only puts its number into a channel; the thread `surfaces` sends the
  signals, so nobody who lets go waits for QEMU.
- The input queue is an unbounded channel from the main thread to the input
  thread, which sends a run of adjacent pointer positions as its last one.

## Invariants enforced

Not section-28 invariants: I-45 leaves the host half trusted, and these are the
app's own defence against a QEMU that sends something wrong.

- Nothing QEMU sends makes the app read outside a buffer it owns or a mapping
  whose file holds the bytes: `geometry` (sizes, stride, the frame's length),
  `Region::map` (the file's length), `Rect::clamp` (every rectangle), the
  per-row bounds in `Update`, the bound in `replace` (the upload's copy), and
  `Pointer::new` (the pointer's image). A surface is shown only if its own
  size, format and row length are those of the frame that was told
  (`Surface::is`). Metal reads the rectangle it is given
  and no byte past its last pixel, rows further apart than they are wide
  included: measured, by a test that puts an unreadable page there.
- A key or a button the guest saw go down is seen coming up, as far as the app
  is told: when its release arrives, when the keys are lost, a menu opens or
  the app quits, and, for a modifier, at the next event of any kind that shows
  it up. A release that QEMU refuses is kept until QEMU takes it.
  What is left: an ordinary key or a button whose release some other
  part of the system takes while the window stays key and no menu opens stays
  down in the guest until the keys are next lost; and an app that is killed
  lets go of nothing.

## Error paths

- No QMP, no D-Bus display, no Metal device: a message and exit 1. An attach
  that is not done within 10 s is the same (`ATTACH_TIMEOUT`, one deadline for
  the monitor's greeting, its answers, six on a machine of the launcher's, and
  the display connection together; after the attach a command on the monitor
  waits for as long as QEMU takes): QEMU
  answers all of them from its main loop, and one that is hung never would.
  A monitor another client holds gives no greeting either, and the message
  names both.
  Until then the launch shows nothing: the attach runs on the main thread,
  before the window and the menu exist.
- A mapping that cannot be made is logged, and from then on QEMU sends this
  listener pixels (see Contract). A scanout that cannot be shown is logged and
  the window is blank.
- A texture that cannot be made leaves the window blank; each later damage
  tries again.
- A frame in a surface that does not come, or that has another size than was
  told, is logged, the window is blank until the next, and the surface goes
  back. One in a surface that is not used any more is passed over: the first
  frame of the size that replaced it is behind it.
- An event QEMU refuses, a call on the display connection or a command on
  the monitor, is logged with QEMU's reason (the first, and then each time
  the count doubles) and the next event is tried. The monitor refuses input
  while the machine is stopped ("VM not running") and when the guest
  has no device for it; a release it refuses is kept for the guest
  (Mechanism). An I/O error on either connection means QEMU is gone:
  it is logged and the input thread stops, and reads what QEMU's monitor said
  last (`Display::ended`: the reason of its `SHUTDOWN` event). The display
  thread ends with its connections and the window keeps its last frame. A
  `Display` that is dropped shuts its three sockets (`Ends`), so its threads end
  whatever QEMU does, and with them the mapping of the last frame; so does an
  attach that is given up. A machine of the
  app's own is then a sheet over the window; of one it attached to nothing in
  the window says so.
- A console whose device takes no size answers `SetUIInfo` with an error. It
  is counted and logged with the other calls QEMU refuses, and nothing else
  changes.
- A file QEMU truncates after the map faults the app on its next read. This is
  inherent to mapping a file a peer owns. A frame on a surface has no such file.

## Performance

With a guest (`docs/MAC-RUNNER.md` M-3; 2026-11-11, an M2 Air, QEMU 11.1.3
under HVF, the scanout 2560x1600 and mapped): an upload averages 1.2 ms and
takes 3.6 ms at worst in a settled session (87 frames), a frame 1.4 ms;
pixels sent in the messages, 1.0 ms over smaller rectangles. Across a guest's
boot the average was 9.2 ms and one upload took 120 ms, which is not
explained. From a key to the guest's next damage: 7.5 to 42 ms, median 11.7,
over 18 keys. The connection is up in 2.4 ms and the first scanout arrives
0.9 ms after the listener registers (0.8 and 1.3 ms with no guest, at
640x480). Not measured: the CPU the app and QEMU use, a stream of full frames
at the display's rate, the making of a texture.

## Prosecution

Prosecute any change to what the listener accepts from QEMU (sizes, strides,
offsets, formats and their byte orders, rectangles, the shared file, the
pointer's image), to what `ScanoutMap` answers with an error (QEMU stops
sharing for good), to the bounds of the copy into the texture, to what is done
while the mutex is held (QEMU waits a second, once, and then stops sharing),
to the bookkeeping of held keys and buttons, the way out included (one
left down in the guest), and to what the guest is told of the window: a size
of nothing, were one sent, turns the guest's display off, and a size told at
every step of a drag is a mode the guest sets at every step.

## Seams

- QEMU's D-Bus display (`org.qemu.Display1.*`), an upstream interface; run
  against QEMU 10.0.2 and 11.1.3.
- QEMU's `qtest` accelerator and protocol, which the size leg's `as_guest.py`
  speaks in a guest's place (a virtio-pci driver of a hundred lines: reset,
  features, one queue, two commands).
- `tools/run-vm.sh`'s `app` and `dbus` display modes ([[sub-substrate-machine]]).
- The guest sees a virtio keyboard, a virtio tablet and gpu0 through QEMU; the
  app knows nothing of the guest.
- The line to the Mac ([[sub-mac-app-line]]): `--mac-line <socket>` serves it
  beside the window, on its own thread, or alone without `--attach`; `--share`,
  `--line-log`, `--snarf-memory`, `--snarf-board`, `--keymap` and `--line-once`
  are its arguments. The Folders menu changes what it shares, on the main thread. The
  same program with `--pasteboard` first is one of that line's two processes for
  the clipboard: `main` looks for it before it does anything else.

## Caveats

- **Not there yet:** a program in the guest asking for the pointer
  (`docs/MAC-RUNNER.md` 4.2 has it as the end state; it needs the interop
  service and a word of the compositor's protocol), a window that says it is
  connecting.
- **Nobody has clicked the Folders menu.** Tests cover the list, what a
  session answers after a change of it, and the file; the menu, the sheet that
  asks for a folder and the one that says what went wrong are untried.
- **Sparkle's windows are driven on a Mac that is nobody's** (`macrunner/updates/test.sh`), with an app that
  has no system in it. What a Close does while a version waits has a unit test (`Now::closing`); that the
  window asks for it then is by reading, and a guest that ran behind an update has not been seen.
- **Where it departs from the design's text.** `docs/MAC-RUNNER.md` 4.2 has the
  mapped scanout uploaded into an IOSurface-backed texture; the app uses an
  ordinary texture and `replaceRegion`. 4.5 names the `qemu-display` crate; the app makes its few
  calls itself (`call_method`) and serves the listener with `zbus::interface`.
- **The path with pixels in the messages is the lesser one.** Read in zbus
  6.2.1 and QEMU 11.1.3, not run: a frame of more than 64 MiB cannot be
  received, one of more than 128 MiB ends the listener's connection, and after
  the guest changes its scanout's size QEMU sends no whole frame until the
  guest next flushes one, so an `Update` in between is cut to the old size.
  None of it applies while the scanout is mapped.
- **A window the guest cannot make a mode of its own size for.** The size
  told is the window's, whatever it is, and the guest takes a mode that fits
  it ([[sub-tapestryd]], [[sub-lictor]]): the size itself where a screen and
  a full-screen surface of it can be made, else the size over a whole number,
  up to four. The picture is then smaller than the view and is drawn at that
  whole number, a guest pixel to a square of the view's, with the division's
  remainder as a bar. The bound is the kernel's 64 MiB a weave: three buffers
  of a full-screen surface pass it at 5.59 megapixels. This app's default
  window is under it; full screen on a 14- or 16-inch MacBook Pro is over and
  gets half as many pixels a side (measured 2026-11-11: told 3456x2160, a
  session at 1728x1080, where the guest before had no session and no
  display). Lictor's trusted screen takes the size times or over a whole
  number, so that its renderer can draw it: not under 800x720, not over
  4096x2160 pixels in all (measured: 640x400 told gives 1280x800, 5120x2880
  gives 2560x1440; before, each gave a guest with no compositor, and Lictor
  is the keyboard and the pointer too). The window's least content, 640x400
  points, is that small on a screen with one pixel to a point. A guest that
  is running follows the window: the scanout had the new size 214 ms and
  282 ms after the size was told, one sample each, 150 ms of which is the
  time the guest waits for the size to stop changing. A mode pinned in the
  guest (`mode W H`, which refuses what it cannot make, and more than
  3840x2160) stands whatever the window does; the scale stops at 200%.
- **A large view's EDID has whole centimetres and no preferred timing.** QEMU
  is told no refresh rate and takes 75 Hz, and its EDID gets no detailed
  timing when a side is 4096 pixels or more, or the pixel clock would pass the
  field's 655.36 MHz, which is from 6.25 megapixels: about 1582x989 points on a
  screen with two pixels to a point (full screen on a 16-inch MacBook Pro, an
  iMac, a Studio Display), 3164x1977 on a screen with one. The base block then
  has the size in whole centimetres, cut and not rounded, and the mode only in
  an extension block. The scale a guest takes is still the Mac's: the unit
  test covers those sizes, and the size leg reads such a block from QEMU
  (4200x700 points told, `111x18 cm` answered, on 10.0.2 and 11.1.3). What
  looks for a preferred mode in the base block finds none. A strip, under a
  centimetre one way and that long the other, has no centimetres at all and
  gives a guest no size; no window is that shape (the least is 640x400
  points).
- **A modifier from a source that gives it no bit of its own.** An event made
  by a remapper or a test can carry only the flag a pair shares. While one key
  of the pair holds that flag, a change to the other that the guest does not
  hold is sent as a press. It is a guess. The same event is the release of a
  key the guest was made to let go of (the window lost the keys while both
  were down), and then the guest sees a press where there was a release; it
  ends when the flag clears, and the script has the case. The other guess
  loses a press that was real, and a key that does not work is the worse of
  the two. Asking the system which keys are down was weighed and not taken:
  its answer is of the moment it is asked and not of the event, and whether it
  follows events made without the bits could only be tried by posting keys
  into a person's session. The mirror: a key from such a source going down
  while its twin on a real keyboard is down has the pair's bits and not its
  own, which is what a release looks like, and is read as one; the guest
  still holds the twin.
- **The pointer's colours are not managed.** The picture is tagged sRGB; the
  pointer's image is given to AppKit as device RGB.
- **The input queue has no bound.** Adjacent pointer positions are sent as
  one (`next_input`), so a stalled QEMU costs one stale position, not
  thousands; keys, buttons, sizes and notches (up to eight a scroll event)
  behind it still queue and are replayed.
- **A QEMU that stops answering its monitor takes the keys with it.** Keys,
  sizes and the pointer share the input thread, which waits for each answer
  for as long as QEMU takes. The display keeps drawing, so the window looks
  alive, takes no input and says nothing.
- **The pointer in a live guest has been tried by script, once**
  (2026-11-12: the Halcyon session at 2560x1600 under HVF, the QEMU on PATH, 10.0.2, the
  app's window not key; `aux-gate/macrunner/m9/ptrA` and `ptrB`). Under the
  launcher that binds the tablet and under the one that does not, the three
  places the paced script sent were the places the guest then said its
  pointer had (1280,800, 600,108, 2559,1599), QEMU refused nothing, and the
  click on the left pane's header moved the keys there: the line typed
  after it is in that pane. The app as it was before the pointer went over
  the monitor was refused every position on the unbound machine ("Mouse is
  not absolute", sixteen times and more) and moved nothing. Captured (the
  paced captured script, the bound launcher only): the guest's pointer went
  from 600,108 to exactly 1900,108 for a move of 650 points at half a point
  to a pixel; the click after it landed on the right pane's header, so the
  line typed next is in the right pane and no pixel of the left pane's
  content changed; and the app's picture has the guest's own arrow (64x64,
  hot spot 4,4) with its tip on 1900,108, where QEMU's frame of that
  moment has none. The frames were looked at, not only counted. The two
  pictures also differ at the two panes' carets, two bars of 4 by 49
  pixels, which is what a blink between the two moments would leave; which
  it was is not shown. What this was not: a person's hand, a key window,
  the Mac's pointer held, a drag, a scroll, or a capture on the machine
  whose tablet is bound to nothing.
- **Nobody has captured the pointer by hand.** What the Mac does with its own
  pointer under a capture is written and has never run: hiding it, holding
  it, the jump to the middle of the picture and the move dropped after it,
  the refusal of a capture that cannot hold it, putting it back on the
  guest's place, and whether macOS asks for a permission before it lets an
  app hold the pointer. A test that tried it would take the pointer from
  whoever is at the Mac, so the windowed test captures in a window that is
  not key, where the app leaves the Mac's pointer alone. The chord, the
  menu item and its tick, and the title are untried too. In a live guest a
  captured pointer has been tried by script only (below). Of the five
  window events that end a capture only the move has run, by script; a
  change of size or of screen and full screen either way have not. Not
  known at all: what Mission Control, the screenshot bar, the lock screen
  or a change of displays do to a pointer that is hidden and held; whether
  the system gives the pointer back when the app dies; whether a key
  equivalent posts the menu-tracking notice in an app that is active (in a
  probe with no window it did not), which would give the pointer back at
  the chord that had just captured it; and that a give-back for a guest
  that never said where its pointer is puts the Mac's on the picture's
  first pixel, which is where the app takes such a pointer to be.
- **The rule for an event made before a change of hands measures the
  clock it once took on trust, and what it measures has not been read.**
  That the Mac stamps a real event on the clock the app reads
  (`NSProcessInfo.systemUptime`) is Apple's word. The legs' events are
  stamped on it by the script, so they show nothing of it. The rule holds
  either way (`stale_at`), with these limits. Where the clocks are apart,
  an event made within the promptest delivery seen of the change is taken
  for one made after it: at a capture the guest's pointer can jump by the
  Mac pointer's way to the middle, and at a give-back a program can be
  handed one made-up motion. Where the events' clock is behind by 50 ms or
  less, live moves are dropped for that long after each change of hands.
  Until an event has been taken promptly, a slow first one is taken for a
  distance, and an event made that long before a change is not told; the
  same holds again when a whole span of five seconds has had no prompt
  event after the last one that did. An event stamped ahead of its clock
  misleads the rule for at most its span and the next (audit round R2's
  first question; no source of such an event is known). And as before: a
  press made more than five seconds before the change and taken after it
  has its place.
- **A captured pointer moves as the Mac's would have.** The motion is
  AppKit's, in points, with the Mac's acceleration, and not the device's own
  counts. A program that wants unaccelerated motion gets none. And it moves
  in the guest pixels a whole point is: at half a point to a guest pixel (a
  2560x1600 guest in 1280x800 points) a mouse moves the guest's pointer two
  pixels at a time, and motion alone cannot take it from an even pixel to
  an odd one. Whether a trackpad's motion comes in parts of a point was not
  settled.
- **One pointer, two devices.** The guest's compositor makes motion of two
  tablet positions that follow each other, and ends such a run at motion
  from the mouse (`usr/tapestryd/src/motion.rs`), so the first position
  after a capture is a place and a program is not handed the captured
  motion twice. That has host tests and a leg of the compositor's battery,
  which ran in a guest both ways (2026-11-12, `sub-tapestryd`: red without
  the line on a motion of -640,0, green with it). The compositor drains the
  tablet before the mouse in each wake: a position and motion that reach it
  within one wake are taken tablet first, whatever order they happened in.
  Nothing keeps them apart. A hand that moves through the chord puts the
  last captured motion and the first position one report of the mouse
  apart, well inside a wake, and behind a slow monitor the app's own queue
  hands them over back to back. What that costs is small, because the base
  is forgotten already: the position is a place, and the last motion moves
  the guest's pointer off it until the next position. A script that wants
  them in order paces itself.
- **On a machine whose tablet is bound to nothing a press can still be seen
  before its place.** The button's report is the mouse's, and nothing orders
  two devices for a guest. The app sends the place ahead (Contract), which
  gives the guest a round trip through QEMU's monitor to take it in; a guest
  that does not read its tablet in that time acts on the press where its
  pointer was. It matters only for a press at a place the pointer was not
  already at (a move is sent for every move of the Mac's pointer over the
  picture, so in use it nearly always was). `tools/run-vm.sh` binds the
  tablet under `THYLACINE_DISPLAY=app` and in no other posture. A tablet
  that is bound and has another name than `tab-pci0` is taken for one bound
  to nothing: the app says so, and each press at a new place costs it one
  report more.
- **A machine somebody else stopped.** QEMU refuses the keys and the pointer.
  The app logs the refusals and the window says nothing (of a machine QEMU
  stopped itself, for want of room on the Mac's disk, the app says so:
  [[sub-mac-app-machine]]). What was pressed then is lost. A release is sent
  once the machine runs; an app that quits before that waits its half second
  and leaves with the release still owed.
- **`gpu0` head 0 and console 0 are taken to be one display.** The picture
  is the display connection's `Console_0` and the pointer is addressed to
  `gpu0` head 0. The attach checks that the second is a display, not that it
  is the first. They are one under `tools/run-vm.sh`'s `app` posture, which
  drops the other display device; on a machine with another display first
  the app would draw one and point at the other.
- **Not driven by any test:** a trackpad's scroll (the notch arithmetic has
  unit tests; the script sends one wheel notch); the middle and side buttons
  (their names have a unit test); the ISO exchange on a real keyboard, and
  the call that asks which keyboard it is (unit test of the rule, the same one
  SDL applies); a real menu, a real loss of the keys and a real left click
  through the window (the test posts AppKit's notifications itself and hands
  the left click to the view); the application ceasing to be active; the two
  D-Bus methods that carry the guest's pointer (the script calls what they
  call, and sets "shown" itself, so a method that did nothing would pass); the
  pointer a guest hides; the cursor rectangles and `NSCursor.set`, the bound
  on the pointer's size as it is applied, and the rectangle going when the
  picture does; a scanout in any byte order but QEMU's own from a real QEMU
  (a unit test draws all four through Metal); Quit from the menu (the test
  leaves through `terminate:` by its own deadline); a hand on the window's
  edge (the script sets the content's size three times in one turn of the run
  loop, so that a drag is told only where it ends is read, not run), full
  screen (how many sizes the transition goes through, and whether any stands
  a quarter of a second, is not known), and a move to a screen with other
  pixels to a point; Sticky Keys and a remapped Caps Lock, whose events have not
  been looked at; how long the size must stand and which run-loop mode its timer
  is in (the size leg passes with any wait under some three quarters of a
  second, none included); that the size is told before any input (no leg has
  both); a console whose device takes no size; the half second the releases
  are given at quit (that the wait ends when asked has a unit test); a
  button held while the machine is stopped and continued (a key is; the
  buttons' account has unit tests against a scripted monitor that answers in
  QEMU's own lines, taken from 10.0.2 and 11.1.3); a display asleep while a script
  runs. An
  upload of part of a frame, after the first, has no unit test and no
  headless leg (QEMU's placeholder is one frame); the guest run of M-3 drove
  it for 87 frames and the picture was QEMU's.
- **Not seen with a guest:** a fitted mode shown at its whole scale. No guest
  has run since the rule was written. It is in the unit tests, on Metal off
  screen (every device pixel of 192 views against the pixel a click on it
  sends, and 27 filled views for which pixels are picture), and in one window
  at two pixels to a point, where the bars are a pixel on every side: AppKit
  made 641x481 points of a content size of 640.5x480.5 (macOS 27.2.1), so a
  window there has no odd pixel to place. Never in a window at one.
- **Two keyboards of different kinds** are read through one call that answers
  for the keyboard last typed on. A key is sent as the place it went down as,
  so it cannot stick; which of two places a key pressed on the other keyboard
  is can still be wrong for that one key.
- **Nobody has compared the glass with the guest.** The test compares the
  pipeline's 1:1 output read back from Metal, and what AppKit draws of the
  pointer; whether the panel shows the same is a person's look.
- **The licence field says `GPL-3.0-only`.** Vote M1 says the app is GPLv3;
  "only" against "or later" is the operator's to settle.

## Provenance
(generated -- incoming `touched` backlinks, newest first; never hand-written)

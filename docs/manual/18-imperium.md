# Imperium and secure attention

`imperium` opens an elevated shell after the operator authorizes a specific
set of capabilities. The authorization applies to that shell and its descendants
and ends on abdication, exit, or expiry. It requires an eligible account with an
enrolled Imperium key. That key is distinct from the ordinary login password.
The owner of a system that was set up at its first start chose it there, or went
without one; see The First Start. Of the key only a check value is stored, so a
forgotten one cannot be looked up.

In Halcyon, secure attention temporarily takes over the display and keyboard.
The Lex curiata dialog shows the requesting identity, process, capabilities and
term. Returning from the dialog restores the workspace and its existing panes.
The dialog is drawn for the display as its service found it when it started,
which is when the system starts unless the service has been restarted: at twice
the size on a display of 150% or more that has the room. It does not follow a
later change of the display's size or scale.

## In Practice

### Authorize a restricted shell

From an interactive Halcyon shell, request only the capabilities needed:

```sh
imperium chown dac
```

The command prints its process ID. Press Ctrl–Alt–F10, then release the keys. If your keyboard uses the
function row for media controls, use its Fn key to send F10.
Ctrl–Alt–Delete remains accepted as a compatibility gesture.
Check that the dialog shows the same process and the intended identity and
capabilities. Enter the Imperium key in that dialog and press Enter. The field
shows masked characters; it does not send the key into the terminal transcript.
Escape cancels the request.

After the verdict, press Enter to return; other keys do nothing there. The elevated shell opens in
the original terminal, in the directory where you ran `imperium`. Inspect its
authority with:

```sh
imperium --list
```

The prompt displays fasces rods while elevated. An axe cue indicates that the
scope includes authority to signal processes across identity boundaries. These
cues describe the shell's authority; the physical secure-attention gesture is
what selects the authorization channel. A copied picture of the dialog is not
proof of that channel.

The supported request operands are:

| Operand | Capability | Effect |
| --- | --- | --- |
| `dac` | `CAP_DAC_OVERRIDE` | Bypass filesystem permission checks. |
| `chown` | `CAP_CHOWN` | Change file ownership. |
| `kill` | `CAP_KILL` | Send signals across identity boundaries. |
| `post` | `CAP_POST_SERVICE` | Publish services for other processes. |
| `power` | `CAP_POWER` | Shut the machine down or restart it with `fshalt`. |

With `dac` an elevated shell changes existing files on the system pool and
creates new ones there. A new file belongs to `system`, whoever creates it. The
files on the system's own disk cannot be changed with any capability; to use a
file of your own in place of one of them, see Namespaces. Such a file is used by
every user, and some of them name commands that then run as the user who opens a
session, so `dac` amounts to more than access to files. In another user's home
an elevated shell changes what exists, and its creates are refused.

With no operands, the tool requests the full Imperium level. Naming operands
restricts the request to that subset. The dialog shows the actual grant and its
term; eligibility alone does not confer authority. Nested Imperium shells are
refused.

### Relinquish authority

Run `abdicate` or `exit` inside the elevated shell. The original shell resumes
without the elevated capabilities. Descendants in the elevated scope are torn
down as part of revocation, including background jobs. Move ordinary long-lived
work outside that scope before authorizing administrative work.

### Cancel or recover

Ctrl–Alt–F10 without a waiting request shows an informational panel. Press a
key to return. A wrong key, cancellation, expired request, changed requester, or
revoked eligibility does not confer authority. Repeated wrong keys cause a
lockout.

If the trusted display cannot complete an episode, the dialog reports that no
authority was conferred, and the workspace returns once every key has been
released. Holding the attention keys for more than five seconds is the usual
cause. The pending request is cancelled and must be issued again. The key prompt
is never moved into an ordinary terminal.

If another program has more than five seconds of graphics work queued, the trusted
display may not appear at all: the screen stays as it was and no authority is
conferred. A screen that did not change after the attention keys is not the trusted
path, so do not type a key into anything on it. Press the attention keys again.

A program that keeps drawing can fill its queue again after each attempt, so if the
second press changes nothing, stop that program or restart the machine. Use a serial
recovery session if you have one. Keys pressed while the display is this far behind
can be lost, so a key can seem stuck: tap Ctrl and Alt once before you try again.

If the graphics device stops responding during an episode, the display cannot
return for the rest of the boot. The trusted dialog, or whatever the screen last
showed, may stay frozen. Keys typed after that go nowhere. They never reach the
workspace, so no program can read a key typed into a frozen prompt. The serial
console reports `lictor: input withheld from the compositor`. Use a serial
recovery session, or restart the machine.

If Lictor itself exits, nothing restarts it, and the display stays dark until
the machine restarts. An authorization under way fails, and the requester reports
an internal error. A request still waiting for the gesture stays pending until its
deadline. A machine booted with `thylacine.serial-sak=1` can still confirm it from
a serial recovery session. Without that setting, restart the machine.

If the display service fails or exits in the moment after the gesture, before
the prompt appears, Thylacine shows no prompt on any console, and the request
stays pending until its deadline. While Lictor is running, press the gesture
again. The serial console reports
`corvus: imperium: episode: over before its query -- no prompt`.

The current QEMU backend uses a neutral dark background during authorization.
The workspace is suspended from display and input while its panes remain alive.
A blurred workspace snapshot is not yet provided by this backend.

### Use a serial recovery session

Serial authorization is available only when the boot configuration includes
`thylacine.serial-sak=1`. In a QEMU serial recovery session, Ctrl–A followed by B
sends BREAK, the serial secure-attention gesture. The development launcher
`tools/run-vm.sh` enables this recovery posture by default; set
`THYLACINE_SERIAL_SAK=0` to test graphical-only operation. Boot firmware that
omits the token leaves serial authorization disabled.

Some serial ports cannot report BREAK, among them the mini UART of a Raspberry
Pi. On such a port the gesture does nothing, whatever the token says, and the
boot log has the line `cons:  this wire knows no break: no secure attention from
it`. Use a graphical session, or a port that reports BREAK.

BREAK and Ctrl–C act as soon as they arrive, even while a program that reads
nothing holds the console and earlier typing is still waiting. About 4,600 typed
bytes wait, in order, for the next program that reads; past that the newest
keystrokes are dropped, and `/ctl/cons` counts them as `rx_drop_side`. When BREAK
opens the trusted dialog it discards the typing that was still waiting, so none
of it reaches the dialog or, afterwards, the shell.

## Technical Details

Corvus checks eligibility and the distinct authorization key. Lictor owns the
physical input and display transport and paints the trusted dialog using baked
fonts. The kernel binds both service instances to a numbered episode. Tapestry,
Halcyon, Beacon and application surfaces cannot submit trusted content or read
the trusted framebuffer through their normal graphics interfaces.

Before the dialog accepts key input, Lictor drains previously admitted graphics
work, excludes ordinary outputs, selects private backing and acknowledges that
the current request is visible. Release events are drained at entry and exit so
an Enter or Escape used by the dialog does not activate a workspace command.

A verified key creates a held grant. The kernel permits redemption only after
Lictor acknowledges successful display restoration. Failure before that point
cancels the grant. Redemption creates the revocable process scope; its existing
lifetime rules then control authority and inheritance.

This backend is qualified separately from future display and input hardware.
The current graphical implementation targets QEMU virtio devices. Raspberry Pi
400 and Pi 500 require their own hardware ownership, DMA and output qualification.

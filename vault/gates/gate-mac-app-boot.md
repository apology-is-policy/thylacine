---
id: gate-mac-app-boot
type: gate
title: "A guest of ours in the Mac app as it is given to a person"
proves: "With Thylacine.app from macrunner/bundle.sh and a ci image's guest, looked at from outside the app: the guest boots in the hidden helper, its picture has the size the window told before the machine ran, and its line to the Mac comes up; macOS counts at most 5% of the helper's CPU time as background work, for the first machine and after a restart; SIGTERM ends the app in order, and then no helper and nothing in its temporary directory is left (boot); the same share for an app that was hidden before its guest had booted (hidden). The same guest drawing by OpenGL has the same picture, the right way up and with its colours in their places, and its frames came on surfaces that nothing copied (gl), or through memory where a surface cannot cross (gl-memory). A helper that is killed is said to have stopped, and the sheet's Restart brings a second guest up in the same window with its line (restart); with nobody to answer, the app ends with 3 and says why, and with the question still open SIGHUP ends it in order (stopped). An app that is killed takes its helper with it, and the next app removes what it left; SIGINT ends that one in order (orphan). A second app on the same disk is refused in QEMU's words, and the first one goes on with its logs where they were (twice). A disk that cannot be opened ends the start with 1 and QEMU's reason, and SIGINT ends the app that says so to a person in an alert (refused). A guest whose disk has no room on the Mac is paused and said to be, and ends in order when asked; the sheet's Continue with no room is another pause, and with room lets it boot (full). A helper that is killed under that sheet is said to have stopped, and the sheet that was taken back is no Quit (lost). A guest that powers off closes the app (off). The line alone, with no window, is ended by SIGTERM as any program (line). With a guest in the bundle: the first run makes a person's system, readable by its owner alone, and boots it, a second app is told that it is running, and the next run boots the same one; the folders on the list beside the system are on the line, and a line of it that is none is said (first); an app killed while it makes the system leaves none, and the next run makes it (cut); a volume it does not fit on ends the start with 1 and leaves nothing of it, and SIGTERM ends the app that says so to a person in an alert (noroom)."
blind-to: "What the picture shows: it wants the size and at least 8 colours, and of a guest that draws by OpenGL that 95 in 100 sampled pixels are those of one that does not (gate-macrunner-headless compares pixels, without a guest). A guest that changes its size while it draws by OpenGL, the picture of an app that was hidden and is shown again, and how fast it draws. Input into this guest. The sheets' words and look: --answer presses a button of the real sheet by its name, and nothing reads the rest. A sheet's own Quit button: Quit comes by a signal. A disk that fills while a guest is in use, and any error but want of room. The sound: every leg is --silent. Quit with a guest that is writing: nothing looks at what the pool holds after the cut. An app started by launchd or the Finder, whose environment and priority are other ones. The first run's small window, and what a person sees when macOS refuses a downloaded app. How fast the guest runs, beyond the class of work macOS takes it for. An app whose window is out of sight for long."
invocation: "macrunner/app/test/boot.sh <build directory> [<leg>...] (THYLACINE_MAC_BUNDLE); about 11 minutes with a ci image's guest, most of it in four legs that boot it (boot 108 s, hidden 95 s, restart 118 s, full 181 s) and lost, which waits for its first write (76 s); a window opens for each leg without taking focus; two guests in twice, one in the rest; full and lost attach a disk image of 500 MB"
created: 2026-12-23
updated: 2026-12-25
---
## Method

Every leg clones the build directory's four images into a directory of its own and gives the app a
temporary directory and a log directory there, so what a leg leaves is looked for where only it writes.
The helper is found by the full path of the program in the bundle under test: one that runs before the
first leg stops the script, because no leg could tell it from its own.

Before the first leg the script starts the app once with no guest to find, which has to end with status 2.
macOS looks a new bundle over before its first instruction, one bundle after another: 3 to 13 s for one with
a guest in it, and a hundredth of a second at the next start. A leg's bound is the app's, so that look is
taken here and its length is printed.

A guest has booted when its console's log, as the app keeps it, has the boot banner's
`Thylacine boot OK` ([[abi-boot-banner]]). The size told and the picture's size are the view's own
lines (`size:`, `finish:`), and they have to be the same: a size told after the machine ran would leave
the guest at QEMU's own. Only `boot`, `hidden`, `restart` and `full` wait for that; `lost` waits for a
pause, the other legs begin when the guest's kernel has said its first line, and `off` has a kernel of
four instructions. A leg ends the app by SIGTERM; `--exit-after` is there in case the
script itself is gone, and makes the app leave its picture and its figures on the way out. The first
app of `twice` has no such option: it goes the way a person's Quit does.

In `full` and `lost` the guest's pool is a clone on a volume of its own that a file of zeros has filled, so the
guest's first write to it needs room there is not. That write comes when the guest mounts its pool,
which a guest that runs its tests at each boot does after about a minute.

What macOS takes the helper for is read from the kernel's account of the process
(`proc_pid_rusage`): its CPU time by quality of service. That is a fact of the process and not of how
busy the Mac is.

## What it has and has not caught

On its first run every leg but `refused` failed: the guest had not booted when the four
minutes were over. macOS had run the helper as work in the background, and the service's second
message, `wait`, comes from there ([[sub-mac-app-machine]]).

Each of these was put into the app alone, and fails the leg it is listed under:

- `boot`: no `wait`; a log that others may read; the line's directory left behind; SIGTERM not heard; the
  window's size told late, or not at all.
- `hidden`: the app's activity ended as it begins (66% of the helper's time was background work, and 0% with it).
- `restart`: the new machine's display not shown; the new machine not told to run.
- `stopped`: the helper's end not heard, or taken for a guest that powered off; an end of the machine's
  sockets kept open in the app; SIGHUP not heard; a sheet that AppKit does not let Quit past.
- `orphan`: SIGINT not heard (`refused` as well); a killed app's directory not removed.
- `twice`: SIGTERM that ends the app without its tidying; one set of logs for two apps; QEMU's reason for a
  refusal not passed on (`refused` as well).
- `full`: the pause not heard; Continue without effect; a second pause not told from the first.
- `lost`: a sheet that was taken back counted as Quit.
- `off`: a guest that powered off taken for a machine that stopped.
- `line`: signals left blocked in the app that has no window; the line's directory left when a log cannot be
  opened.

A size that is told late is right in the picture in the end, because a guest takes a new size while it runs.
So the legs read the size the guest's display came up at as well.

The alert of a failed start lets Quit past whatever its window says of that, so there is no fault to try
there; a sheet does not.

# Shutting Down

A shutdown ends every login session, writes everything to the disk, and switches the machine off. It begins with the machine's power button or with the command `fshalt`. Both take the same steps, and the console reports each one.

Programs that are running when the shutdown begins are ended as they are at a logout. Work that a program has not saved is lost, and the programs receive no warning first.

The machine stays on if the disk could not be written, and the console says what to do next.

## In Practice

### Shut down with the power button

Press the power button once. In the Mac app, quitting the app presses it.

A press while the machine is still starting is remembered. The machine finishes its start and then shuts down.

### Close the window on a Mac

In the Mac app, closing the window saves the machine as it is and ends the app. **Close Window** in the **Thylacine** menu does the same. The machine continues from there when the app is opened again, with every program as it was. To shut the machine down, choose **Quit Thylacine**.

The login sessions stay open. Whoever opens the app while the same person is logged in to the Mac continues in them, and no passphrase is asked for. Shutting the machine down closes them.

Connections to the outside do not continue. A program that had a network connection, or a file of a shared folder open, gets an error and has to open it again. The shared folders and the clipboard are available again without a new login.

The saved machine is encrypted with a key in the Mac's login keychain, which the password of the Mac's user opens. It is used once, and it works only with the same version of the app's machine, on the same Mac, and with the disks unchanged. If the machine cannot continue from it, or was not saved completely because the app or the Mac stopped, the system starts from the beginning and the app gives the reason. Files are then as they were last written to the disk, as after a power cut.

If the keychain is locked, its question was refused, or the reading was interrupted, the app asks what to do. **Try Again** reads the saved machine again. **Quit** ends the app and keeps the saved machine for the next time. **Start From the Beginning** gives the saved machine up. It is not offered while one of the system's own disk images is missing, because no start works without it.

A saved machine takes up to as much of the Mac's disk as the machine has memory, which is 2 GB, and leaves 1 GB of the disk free. If the machine cannot be saved, the window opens again with the reason, and the machine keeps running.

A machine that uses OpenGL cannot be saved. Its window closes and it stays paused in the Mac's memory. Click the app in the Dock to continue.

While a newer version of the app waits to be installed, the machine cannot be saved. Closing the window then asks whether to shut it down. See A Mac's Folders and Clipboard.

### Shut down from a shell

Shutting down requires the right to end the machine, which an elevated shell can have:

```sh
imperium power
fshalt
```

`imperium power` asks for that right alone and is confirmed as described in Imperium and secure attention. `fshalt` then ends the shell with every other session, for all users. A shell opened by `imperium` without operands has the right as well.

Use `fshalt -r` to start the machine again instead of switching it off.

### What the console reports

A shutdown that goes well prints these lines and takes a few seconds:

```
shutdown: the power button was pressed
shutdown: switching off: ending the sessions
shutdown: every session has ended
shutdown: the file server is saving
shutdown: everything is saved
shutdown: the file server has stopped
power: switching off
```

The first line is `shutdown: a program asked for it` after `fshalt`, and also when the system had to start the button's driver anew while the machine was being shut down.

The shutdown waits at most 15 seconds for the sessions to end and at most 20 seconds for the file server to stop after it has saved. It then continues and says so.

### When the disk cannot be written

If the file server cannot save, the machine stays on without logins. The last two lines on the console give the reason and the effect of the next press:

```
shutdown: the file server did not save: I/O error; the machine stays on
shutdown: press the power button to try again; if that fails too, the machine switches off without saving
```

Press the button. The machine makes another attempt to save and switches off. If that attempt fails too, the machine switches off without saving, and everything written since the last successful save is lost.

| Reason | Meaning |
| --- | --- |
| `the file server did not save:` and an error | The disk refused a write or has no room. Another attempt succeeds once the cause is gone. |
| `saving failed, and the file server can save nothing more` | The disk refused a write at a point after which the file server accepts no more. Another attempt fails as well. |
| `the file server does not answer:` and an error | The file server could not be asked to save. |
| `the file server has not answered in 30 s` | The save is still in progress or the disk hangs. The machine switches off by itself when the save completes. Press the button only to switch off without it. |
| `the file server has ended without an answer; what it had not saved is lost` | The file server stopped before it had saved, or the button's driver was started anew and did not hear that it had. In the first case, what was written since the last successful save is lost, and no other attempt can save it. Press the button to switch off. |
| `no file server is running; if there was one, what it had not saved is lost` | The button's driver was started anew while the machine was running, and found no file server. It cannot tell whether there was one before. Press the button to switch off. |
| `the sessions could not be ended:` and an error | The shutdown has not begun to save. Press the button to try again. |

In the Mac app, a sheet shows the reason and offers **Press Power Button** and **Power Off**. **Power Off** cuts the power at once.

`everything is saved, at the second try` means that the first request to save failed. If a file's record on the disk was damaged before, the last write to that file is lost. All other files are saved, and the machine switches off.

### When the power is cut

The system saves what programs write about 6 seconds after it was written. After a cut of the power, or an empty battery, the disk holds each file as it was shortly before the cut. Two files can be from moments up to a second apart. Later changes are lost: usually those of the last 6 seconds, and more if the disk was slow or refused a write. Text that a program still holds itself, such as an edit that has not been saved, is lost as well.

A program that saves a file with a request to the disk, as the editor Nora does, has it on the disk when the save is reported.

Shut the machine down before you remove its power where you can. A shutdown saves everything and reports it.

### When both disks are unavailable

On a board that has the system and the users' files on one SD card, a single program serves both disks. If that program ends, or the card is removed, the system can reach neither disk until the next start. The console then shows:

```
Both disks are unavailable until restart. Unsaved changes may be lost.
```

On a graphical display the same sentence stands in a dark red strip at the top of the screen, in the session and on the screen of secure attention. The strip stays until the machine is started again.

Files on the card can no longer be opened or saved, and a shutdown has no disk to save to. Remove the power, check that the card is seated, and start the machine again. The card then holds each file as it does after a cut of the power.

### On a machine without a power button

On some boards the system cannot read the power button. There, `fshalt` is the only way to begin a shutdown, and the steps and lines are the same.

If the file server cannot save, nobody can press a button to agree to a loss. The machine then stays on and makes another attempt by itself, after one minute at first and later after up to an hour:

```
shutdown: the file server did not save: I/O error; the machine stays on
shutdown: it is tried again in 60 s; whoever cuts the power before loses what is not saved
```

The line about the power is repeated while the file server takes its time. Cut the power only if you accept that loss.

The machine switches off without a save only if no attempt can save anything more: the file server has ended, or it says that it `can save nothing more`. The second is what a refused write to an SD card leads to. The console says a minute before that the machine switches off.

On a Raspberry Pi, `power: switching off` means that the kernel has asked the board to halt. A halted board can stay powered. Wait for `everything is saved`, `the file server has stopped` and `power: switching off`, then check that the power is off before you remove the card.

### Errors from `fshalt`

| Message | Cause and response |
| --- | --- |
| `permission denied: run it under` `imperium power` | The shell does not have the right to end the machine. Run the command in a shell opened by `imperium power`. |
| `power-key is not running, so nothing would switch this machine off` | The command has ended nothing. Save your work and log out, then switch the machine off from outside. |
| `the machine is still starting; try again when it is up` | The start is not over. The command has ended nothing. |

## Technical Details

`/ctl/power` holds the state of the machine: `starting`, `open`, `closing off` or `closing reboot`, the last two with the number of homes, programs and files that are still being closed. Every user can read it. Writing it requires `CAP_POWER`, or the host owner's authority.

`fshalt` writes one word to that file and ends with its session. `power-key`, the power button's driver, carries the shutdown through. The system starts it, also on a board whose button it cannot read. It ends the sessions through the kernel, waits until every home directory is unmounted, asks the file server to write everything and stop, and then asks the firmware to switch off or restart the machine.

Services of the system run until the machine is off. A service that keeps a file open without syncing it can lose its latest writes to that file.

A change waits in two places before it reaches the disk. The kernel collects small writes at the end of a file and passes them to the file server after 1 second. The file server writes all changes to the disk together, 5 seconds after the oldest of them, or sooner when there are many. The disk of an idle machine is not written to. The word `thylacine.commit-interval=S` on the kernel's command line sets the file server's time in seconds, up to 86400. With `0` neither place saves by the clock: a change then reaches the disk when a program syncs, when room is short, or at a shutdown.

The machine can be switched off by software only where the firmware offers it. Elsewhere the console reports that everything is saved and that the machine can be switched off by hand.

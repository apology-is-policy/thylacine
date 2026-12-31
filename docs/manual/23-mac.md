# A Mac's Folders and Clipboard

When Thylacine runs in its app on a Mac, every login session has a file tree at `/mnt/mac` that the app serves. The tree holds the folders the Mac's user has chosen to share and the text on the Mac's clipboard. Ordinary commands work on it: a shared folder is read and written like any other directory, and the clipboard is one file.

The app decides what the tree contains. Nothing on the Mac is shared until its user shares it, and each folder can be made read-only. The guest cannot ask for a folder, and the tree gives it no way to reach a file outside the shared ones.

`/mnt/mac` is present only when the app is connected. On other machines the directory is empty. A network mount serves the same purpose there; see Remote files with Haul.

## In Practice

### Share a folder

In the app, choose **Share a Folder…** in the **Folders** menu and select a folder. It appears at once in every session as a directory of `/mnt/mac/folders`, under the folder's own name:

```sh
ls /mnt/mac/folders
cp /mnt/mac/folders/work/notes.txt .
```

`work` stands for the name of the folder that was shared. When two shared folders have the same name, the second is shown as `work-2`. The characters `/` and `=`, and line ends, in a name are replaced by `-`.

The folder is the one that was selected, on the disk it was on. If it is replaced by another folder at the same place, that one is found the next time a program looks in `/mnt/mac/folders`. If its disk is taken out, the name stays and leads nowhere until the disk is back. A link put in its place is not followed.

The app's own directory, which holds the guest's disks, cannot be shared. It cannot be entered from a shared folder above it either.

The app remembers the shared folders and shares them again the next time it starts. The guest can read and change a folder's contents from the moment it is shared, with the rights of the Mac's user.

### Make a folder read-only, or stop sharing it

Each shared folder has a submenu in **Folders** with **Read Only** and **Stop Sharing**. Both take effect immediately, for files that are open in the guest as well.

A file that a program held open when either was chosen can no longer be used: every request on it fails with `stale file handle`. After **Read Only** the folder is available again under the same name, so opening the file again is sufficient. A program whose working directory was inside the folder must change to it again.

In a read-only folder, creating, writing, renaming and removing files fail with `permission denied`. Changing a file's mode or times fails with `read-only file system`.

### Copy text between the guest and the Mac

`/mnt/mac/snarf` holds the text on the Mac's clipboard. Reading the file pastes from the Mac, and writing it copies to the Mac:

```sh
cat /mnt/mac/snarf
echo 'text for the Mac' > /mnt/mac/snarf
```

Each write replaces the whole clipboard, and takes effect when the program closes the file. A program is not told when macOS refuses the text at that moment, so a script that depends on it reads the file back. A clipboard that holds no text, such as one with a picture, reads as empty. The file cannot be opened for reading and writing at the same time, and neither a read nor a write can exceed 16 MiB of text. A write that is refused because the text is too long, or because the app has no memory for it, leaves the clipboard as it was.

macOS can ask on the Mac whether Thylacine may read the clipboard. The read waits for the answer, and the shared folders stay usable meanwhile. When the answer is no, the read fails with `permission denied`, and so does every later read until something is copied again or macOS is set to allow it.

A script can see whether something else has been copied without reading the clipboard. `qid` prints a number for it that every copy raises, the `v3121` in this example:

```sh
qid /mnt/mac/snarf
```

```
f:v3121:0x8000000000000002  /mnt/mac/snarf
```

Ask for the number first and read the text after that. While `qid` prints the same number, the clipboard still holds the text that you read. If the read failed, read again.

`v0` says nothing about the text: read the clipboard again when you need it. You see `v0` when the Mac does not say its number. You also see it from a read that brought no text until the next copy, since the text can still arrive without a new number.

Whoever can run a program in the session can read the Mac's clipboard this way, including anything a password manager has placed on it.

### Move files into and out of a shared folder

`mv` between a shared folder and the guest, or between two shared folders, copies the file with its times and mode, and removes the original once the copy has been written to disk. It takes as long as a copy, and an interrupted move can leave a file named `.mv-` followed by numbers beside the target; the original is still there in that case.

### Reach a server on the Mac

The app does not connect the guest to servers that listen only on the Mac's own loopback address, `127.0.0.1`. Such servers commonly accept every request without asking who sent it. Use a shared folder to exchange files. A server that must be reached from the guest has to listen on the Mac's network address, where other computers on that network can reach it too unless the Mac's firewall prevents it.

### Press the Super key

In the app the Mac's Command key is Super, and its Option key is Alt. Super+H, which opens a shell in a new pane of Halcyon, is Command-H, and Super+Shift+Q, which closes a tile, is Shift-Command-Q. While the app is in front and shows the guest, that shortcut does not log you out of the Mac, not even when a question of the app's has the keyboard. While one of the app's menus is open the keyboard is the Mac's, and the shortcut asks whether to log out. A chord counts once, however long its key is held.

The guest uses the keyboard layout of the Mac and follows it when you change it. Another one can be chosen on the top rail of Halcyon; see Halcyon. The right Option key types the characters that the layout has on it, such as `@` on a German keyboard, and the left one is Alt. A few layouts have a key that types several characters at once; such a key types nothing in the guest. The number pad always types numbers. Caps Lock is the Mac's: it turns letters into capitals in the guest while it is on, also at the login and at the trusted screen.

The app keeps three commands of its menus: Command-Q quits, Control-Command-F or Globe-F enters and leaves full screen, and Control-Command-G captures the pointer. A shortcut that you give one of its menu items in **System Settings** is the app's too. Command together with Control or Option goes to the Mac first, as in every app; Option-Command-Escape opens the window to force an app to quit, unless the Mac's shortcuts are sent to Thylacine.

macOS takes a few shortcuts before any app sees them. Unless they are sent to Thylacine, they do not reach Halcyon:

| Shortcut | On the Mac | In Halcyon |
| --- | --- | --- |
| Command-Tab, Shift-Command-Tab | changes to another app | next or previous tile of a stack |
| Shift-Command-3, 4 and 5 | takes a picture of the screen | moves the tile to workspace 3, 4 or 5 |
| Command-Space | opens Spotlight | nothing |

**Send Mac Shortcuts to Thylacine** in the **View** menu sends them there. The switch is off at first, and the app remembers it. While it is on and Thylacine's window has the keyboard, macOS acts on none of its shortcuts but those for accessibility. Those in the table go to Thylacine, and so do others, such as Control-Up for Mission Control. When another window has the keyboard they are the Mac's again. To change to another app, click its window or its icon in the Dock. If the app stops answering, macOS has its shortcuts back a few seconds later. To force the app to quit then, click another app and choose **Force Quit…** in the Apple menu.

Two ways need no switch: a click on a tile's header shows that tile of a stack, and with the screenshot shortcuts of the Mac turned off in **System Settings**, under **Keyboard**, **Keyboard Shortcuts**, those three reach Halcyon.

### Read the system's log

The programs that make up the system report in a log what they do: a service that starts, a login that failed, and the reason. A program that a user starts can write to the log too, unless it runs confined, and a line does not name the program that wrote it. The screen does not show the log. The app keeps it on the Mac in `~/Library/Logs/Thylacine/console.log`, readable by the Mac's user alone. The app starts a new file with each run, and when a file has reached 4 MiB. The file before it is `console.log.old` in the same folder.

### Get a newer version of the app

The app can look for newer versions of itself. It asks once whether it may do so by itself; **Check for Updates…** in the **Thylacine** menu looks at once. When there is a newer version, the app shows what is new in it and installs it only after a confirmation.

To install it, the app shuts Thylacine down as **Quit Thylacine** does, replaces itself and starts again. The new version then updates the system on the Mac, as the next part describes. An update that the app has downloaded and checked is also installed when the app ends in another way. Until then, closing the window asks first: **Shut Down** shuts the machine down, and **Cancel** leaves the window open. The machine cannot be saved then, because the newer version cannot continue a machine that the older one saved. An update can be declined until **Install Update** is chosen. After that it is installed as soon as the app ends.

A version of the app that was built from the source does not look for newer ones, and its menu lacks the item.

### Update the system, and go back

Each version of the app brings a version of the system: its kernel, its programs and the files that belong to them. When the app is newer than the system, it updates the system the next time that starts from the beginning. The user's files, accounts and settings are on a disk of their own and stay as they are. The window's title says that a new version starts until the system asks for a name.

Before an update the app makes a copy of the system, which takes room only for what changes in either of the two afterwards. To return to it, choose **Go Back to Before the Update of** followed by the date in the **System** menu. What has changed since the update is not in the copy. It stays in the updated system, which is kept and has a line in the same menu.

After going back, the app leaves the system at its older version. **Update to This Version's System…** updates it again, and so does the next newer version of the app.

If an updated system has started and has not come as far as to ask for a name, the app asks at its next start whether to go back, to try again or to quit. If the app cannot update the system, for example because the Mac's disk is full, it says why and starts the system as it was. It tries again at the next start.

### Change to another system

To begin with an empty system, choose **Start With an Empty System…** in the **System** menu. The app shuts Thylacine down and starts the new system, which asks for a name and a passphrase. The other one stays on the Mac with everything in it.

The **System** menu then has a line for each system that is kept, with the time it was made and its version. Choose the line to change to that system. Files are carried from one system to the other through a shared folder, which both of them see.

### Remove a system that is kept

The **System** menu has a line to remove the copy from before the last update, and one for each other system that is kept. Each says how much room this gives back to the Mac's disk. The app asks before it removes one. What was in it cannot be restored, except from a backup.

A passphrase that is set anew is new in the system in use alone. The copy from before the update and the other systems still open with the earlier one. If somebody else may know that one, remove them, or change to each and set a new passphrase there.

The next update removes the copy from before the last one by itself. The app removes no other system unless it is told to.

### Where the systems are

The app keeps the systems in `Library/Application Support/Thylacine` of the Mac's home folder. The one in use is the folder `system`; the others are `system.1`, `system.2` and so on. In each, `pool.img` is the disk, `pool.key` is the key that opens it, and `version` names the version of the system that it starts with. The versions are in the folder `versions`. The app adds and removes them as they are needed.

### Back up the systems

Time Machine backs up the app's folder with the rest of the Mac's home folder, and every system in it. The disk of a system is one file, `pool.img` in the system's folder. The Finder shows it as about 69 GB, though it takes up only the space of what is stored in it, and with time up to 2 GB more for the names and places of the files. It holds about two million files.

On a backup disk in the APFS format, which is the usual one, a backup copies the parts of the file that have changed since the last one. A backup disk in the older Mac OS Extended format receives the whole 69 GB each time the system has been used. To leave the systems out, add the folder `Library/Application Support/Thylacine` to the exclusions in the Time Machine options of System Settings.

To restore a system, quit the app and put the whole folder `Thylacine` back. The disk cannot be opened without the key beside it, and a system does not start without its version. A machine that was saved when its window was closed is not part of a backup, so a restored system starts from the beginning. Its files are as they were last written to the disk when the backup was made.

### Errors

| Message | Cause and response |
| --- | --- |
| **Thylacine cannot change the system**, in the app | The Mac's disk has too little room for one more system, or files of the chosen one are missing. The message says which. The system in use goes on. |
| **Thylacine could not update your system**, in the app | The message says why. The system runs with the version it had, and the app tries again at its next start. |
| **Thylacine has not started since its update**, in the app | The updated system has not asked for a name. Choose **Go Back** for the system from before the update, or **Try Again**. |
| `newns: /mnt/mac not mounted`, followed by a reason, at login | The app was not connected when the session started. The session works without the tree. Log in again once the app is running. |
| `stale file handle` | The folder is no longer shared, or was shared again or made read-only or writable since the file was opened. Open the file again under its name in `/mnt/mac/folders`. |
| `permission denied` | The folder is read-only, the Mac's user has no right to the file, or the directory is the app's own. |
| `permission denied` on reading `/mnt/mac/snarf` | macOS does not let the app read the clipboard, or the Mac program that copied the text did not deliver it. Allow it in the Mac's **System Settings**, under **Privacy & Security**, or copy the text again. |
| `input/output error` on reading `/mnt/mac/snarf` | The Mac program that copied the text did not deliver it, or what it copied is not text, or other programs were changing the clipboard all the time. Copy it again on the Mac. |
| `input/output error` on opening `/mnt/mac/snarf` for writing, and on every read | The app on the Mac was replaced or deleted while it ran. Shut Thylacine down and start the app again. |
| `no such file or directory` for a shared folder that is listed | Its disk is not connected, or the folder was moved or deleted. Connect the disk, or share the folder again from its new place. |
| `too many open files in system` | The programs of all sessions, or of this one, have more files of shared folders open than the app allows. Close some. |
| `input/output error` on every file of `/mnt/mac` | The connection to the app was lost while the session was running. The app connects again by itself, and a new login mounts the tree over the new connection. |
| `file too large` | More than 16 MiB of text was read from or written to `/mnt/mac/snarf`. The Mac's clipboard is unchanged. |

## Technical Details

### How a request reaches the Mac

The machine has a virtual serial device with a port named for this purpose. A driver in the guest posts it as the service `/srv/mac`, and each session opens that service when it starts, before its first program runs. The app is a 9P2000.L file server at the other end. The guest's kernel treats the tree as it treats any 9P mount: it checks permissions, resolves names and sends the remaining requests to the app, which carries them out as the Mac's user.

Sessions share the port but have separate connections, so a session that reads a large file does not hold up another one. The driver passes data between the kernel and the app without interpreting it.

### Ownership and permissions

Every file in the tree is reported as belonging to the user who logged in, with the owner's permissions that the file has on the Mac and none for the group or others. The Mac's own user and group numbers are not shown, because they name no user in the guest. A request to change the owner fails with `operation not permitted`. In a read-only folder the reported permissions contain no write bit, which is why the kernel refuses most changes there before the app is asked.

### Symbolic links

The app never follows a symbolic link on the Mac while it opens a file. It reports the link, and the guest's kernel resolves it within `/mnt/mac`. A link to another file of the same shared folder therefore works if it is relative, and a link to a place on the Mac outside the shared folders leads to a name that the tree does not have.

### Locks

Programs in the guest can lock files in a shared folder, and their locks exclude each other across all sessions. The app keeps these locks itself, and drops them when the folder is no longer shared. A program on the Mac that locks the same file neither sees them nor is seen by them.

### The clock

The guest's clock starts with the Mac's time. While the Mac sleeps, or the machine is stopped, the guest's clock can fall behind. The kernel compares it with the machine's clock chip, which tells the Mac's time, once a minute, and moves it by what the two have come apart. After a sleep that is forward by the time that was missed. When the Mac's own clock was set back, it is back by as much.

A program that waits for a number of seconds waits for the rest of them, whatever the clock does. Most programs that wait for a time of day do the same: they work out the seconds when the wait begins. A program can also give the system the time itself. A Linux program that does so is woken when that time has passed, and a ported C program looks at the clock again within a minute.

A clock that was set by hand or from the network keeps its difference to the Mac's.

### When the connection is lost

The app starts the machine and ends it, so the tree is normally there for as long as the guest runs. If the connection between the two breaks, the app makes another one, but a mount made over the old one fails from then on. Because each process has its own view of the file tree, copied when the process starts, mounting the tree again in one program would not mend it for the others. A new login obtains a new connection for all of its programs.

A file that was opened for writing on `/mnt/mac/snarf` sets the clipboard even when its connection ends before the program closes it, with the text written up to that moment.

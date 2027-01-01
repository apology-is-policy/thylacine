# Powering off

Status: BINDING. Votes M12, M16 (2026-11), M124 and M125 (operator, 2026-12-24), M131, M132 and M133
(operator, 2026-12-25). What is left out is in section 9.

How a running Thylacine is shut down in order: who may ask, who does it, what is ended first, and
when the power goes. `docs/MAC-RUNNER.md` 4.4 has the Mac app's side (Quit).

## 1. What is decided

- **Power is a file** (vote M16). The kernel alone can switch the machine off, through PSCI. It does
  so when `off` is written to `/ctl/power`. Everything orderly is done before that by programs that
  anyone can read. Plan 9 does the same: `fshalt(8)`, and `reboot` in cons(3).
- **The power button's driver does it itself** (vote M131), whoever asked: the code is a library of
  `fshalt`'s that the driver calls. A driver starts no process, so I-34 stands as it is.
- **A right of its own** (vote M124). The file opens for writing to a holder of `CAP_POWER`, or of
  `CAP_HOSTOWNER`. `CAP_HOSTOWNER` alone would shut the power button out: it is elevation-only, so no
  program that the system starts can hold it. Admitting the system identity instead would let every
  service end the machine, which I-22 is there to prevent.
- **A person may ask from a shell** (vote M132). An imperium can give `CAP_POWER`; the shell's own
  program, `fshalt`, then only asks.
- **Every login session ends first** (vote M125). A program's unsaved work is lost, as at a logout.
- **A machine that can save nothing more is switched off when a person insists** (vote M133): the first
  try says so and leaves it on, the next goes on without the save. Where nobody can read a button, nobody can insist:
  there it says so and goes a minute later (operator, 2026-12-28; section 7).

## 2. The right

`CAP_POWER` is bit 15 and fork-grantable. The system hands it down as kernel -> `joey` -> `warden` ->
`power-key`, and nowhere else: `LOGIN_CAPS`, a session's mask and every other driver's manifest leave it
out. A manifest names it as `caps = ["power"]`. It confers nothing but the words of section 3.

The driver also has to reach the file server's control tree, so it holds `CAP_TCB_DIAL` too
(`caps = ["power", "tcb-dial"]`).

The other way to it is an imperium (`imperium power`, IMPERIUM-DESIGN 6.6). Because a fork carries the
right, only a scope whose end takes every member along may give it, so the kernel refuses it in any grant
that does not propagate.

## 3. `/ctl/power`

Writing takes one word or two, whole in one write; anything else is `EINVAL` and does nothing.

| Written | Does |
|---|---|
| `hangup off`, `hangup reboot` | begins the shutdown (section 4) and keeps which of the two it ends in. The first asker's choice stands. Asking again ends what is there still, and no longer waits for a program that hangs in its last close |
| `off` | PSCI `SYSTEM_OFF`, at once; without PSCI the board's power block, which has the firmware halt |
| `reboot` | PSCI `SYSTEM_RESET`, at once; without PSCI the board's power block |

The right is asked at the open and again at each write, of the process that writes: a descriptor
passed on gives nothing. A refusal is `EACCES`. `off` and `reboot` do not ask whether a shutdown has
begun, as Plan 9's do not. A machine with neither answers `EOPNOTSUPP`.

`hangup` from a process that the hangup itself will end is a request to somebody else. It answers
`EOPNOTSUPP` unless a **keeper** has the file open for writing: a process that has `CAP_POWER` and goes on
when the sessions end. That is how `power-key` says that it will carry the shutdown through. A process goes
on if no login started it (IDENTITY-DESIGN 9.9.1) and it runs as the system. The right alone does not make
a keeper, since an imperium gives it to programs of a session.

Until `joey` has said that the start is over (`SYS_BOOT_COMPLETE`), `hangup` answers `EAGAIN` and ends
nothing: the file server would be stopped under a `joey` that still needs it, and an init that fails
its boot is an extinction, not a machine switched off.

Reading is open to everyone and gives one line: `starting`, `open`, `closing off N` or
`closing reboot N`, where N counts what is not finished yet (section 4). `poll` reports the file
writable once the machine is up, so that a `hangup` is taken, and readable once it is closing.

The state is not kept over a start and has no way back: once closing, a machine ends or is switched
off by hand.

## 4. Ending the sessions

`hangup` runs under the process table lock, in one walk:

1. The state becomes closing. From here a process that is to lead a login session is refused: it is
   ended at its birth, before its first instruction, as one that cannot start a session is today.
   The state is read where the session is armed, under the same lock, so a session is either refused
   or seen by the walk. A process that is to take a user's identity is refused in the same way: a login
   that has the passphrase already, and no child yet, starts nothing any more.
2. Every leader of a login session is ended with the hangup note. The kernel then ends the rest of
   that session, as it does at every logout.
3. Every other process of a user's is ended too, whatever started it: step 2 reaches what a login
   started, also a program that made a session of its own. One kind is left alone, the server of a user's home, which has to take
   what the ended programs still write as their files close. Its login ends it after them. The kernel
   knows it by a mark that it gets at its birth: a login's child that takes a user's identity, may post
   a service and leads no session. Whose child it is at the time of the walk says nothing, since its
   login may have died, and a login has other children that run as the user.

A user's process is one whose principal is not the system's. The walk is not a kill by the asker
(I-26 does not apply): the kernel ends sessions here as it does when a leader exits, and only a
holder of the right can cause it.

Each is ended with the hangup note and has its last close: what it still holds back is written. Such a
close can wait for a server that will not answer, the program itself among them. So a second `hangup`
kills what the walk still finds, which forces a close that is under way (ARCHITECTURE.md 7.9.1 part B).
What such a program held back goes to the kernel's closer, which writes it, unless the server refuses it
or is gone. That is a file of the system's: a home is attached strictly, so the kernel holds no write to
its files back.

N of section 3 counts the logins (the holders of the session factory's role) that have a child, the
servers of homes whose login is gone, the programs that have been ended and are still there, and the
closes that the closer still has to do. A login has a child from the moment it starts the home's server
until it has unmounted the home and reaped it. A program that has let go of the home may still hold a file
of the system's: it is there until its last file is closed or left to the closer, so the programs are
counted before the closer is asked. At 0 every home is taken down and every ended program's writes are
sent, and no home is put up any more. N can still rise for a few seconds after that: a child whose
identity was refused is its login's child until the login gives up on it. It has run nothing and holds no
home. And a home's server that never got its client, because its login gave up or died before, counts for
as long as it waits.

`joey` reads the state before it offers a new login prompt, and offers none when it is closing.

## 5. Carrying it through

`fshalt` at a shell that has the right writes `hangup off` (`-r`: `hangup reboot`) and is ended with its
session. `power-key` sees the state change and does the rest, as it does after a press. The code is
`fshalt::carry`, and it goes in this order:

1. `/ctl/power` is open already. After step 4 no file can be opened through the root.
2. It writes `hangup off`, unless the state is closing already. A machine that is still starting is
   waited for first, without a bound: its start ends or fails by itself.
3. It waits until N is 0, for 15 seconds at most: a login ends the server of a home that something still
   uses after 10. After 5 seconds it writes the `hangup` once more, for a program that hangs in its last
   close (section 4).
4. It reads the daemon's pid from the file server's `halt` file and writes `halt` to it (section 6). The
   answer comes when everything written so far is on the disk. It then waits for that process to end,
   for 20 seconds at most, and a twentieth of a second longer: on a card its server says then how the slot did (BOARD-STORAGE-DESIGN.md 12), and nobody else waits for that line. A machine that never had a file server has nothing left
   that could be saved: it says so and goes on. That is one where neither `/srv/stratum-ctl` nor
   `/srv/stratum-fs` is there. The kernel takes both names away when the process ends, and nothing takes
   them before. The driver looks for them when it starts and at each press, before it ends the sessions. If
   they were there once and are gone, the server has ended, whether it was asked or not: what it had not
   saved is lost, and that is a save that failed. Once it has answered that everything is saved, it is not
   asked again, also if the machine then does not switch itself off.
5. It writes `off`, or `reboot`.

Each step says on the console what it does, in a line that begins with `shutdown: `. The driver has no
console descriptor and says it through `SYS_PUTS`, which is the log. On a graphical console the log is
off the screen (`DISPLAY-MODES.md` 3.5), but not the lines of a program that has opened `/ctl/power` to
carry a shutdown through: they are on the screen and in the log. A wait that runs out
says so and the shutdown goes on: what step 4's answer covers is safe, and a machine that never switches
off is worse than a daemon that did not end in order.

A save that fails is another matter: not everything is known to be on the disk. There is one rule for
every such failure, whatever its reason (vote M133, for the pool that can save nothing more). The first
time, the console says why, the machine stays on, and the last line says what the next press does. The
next press tries again. If that saves, the shutdown goes on as if nothing had been. If it fails too, the
machine ends without the save. So nothing is lost that another try could have saved, nothing is lost
before a person could read of it, and the button always leads to an end.

- The file server refuses the `halt` with EIO: a write to the disk failed, or a write was lost before, and
  that request has saved the rest. It is asked once more at once. If that goes through, the console says
  that it took a second try and what may be lost, and the shutdown goes on.
- It answers EROFS: a commit failed on the disk, and it can save nothing more until the machine has been
  started again.
- It answers anything else, no room on the disk among them, or cannot be asked.
- It does not answer. After 30 seconds the console says that, and that a press ends the machine without the
  save. The answer is still waited for: a save that takes longer than that ends the machine by itself. So a
  thread of its own asks the server, and the driver listens to the answer and to the button. It is the same
  at a second try, whatever the line before it said: a save that is late has not failed.
- It ends without an answer. Then no other try can save anything, and the next press ends the machine.

Only a press after that last line counts as its answer. One from before may still be on its way through
the thread that hears the button, so the driver waits a twentieth of a second and then forgets what came. A driver that was
started anew has told nobody yet, and says it again first. If the sessions could not be ended, nothing has
been tried, and the next press begins again without that consequence.

The driver runs from the initial `/bin`, so none of its pages comes from the file server it stops.

## 6. The file server

Stratum's `/ctl` has a file `halt`, for the system principal alone (`--system-uid`, as the two key
verbs). Reading it gives the daemon's pid. Writing `halt` commits the pool, answers, and then stops the
daemon as `SIGTERM` does: no new connection, each request in hand finished and answered, the last
commit, the unmount, the exit. A commit that fails is the write's error, and the daemon goes on.

The answer covers every write that was answered before. So it is an error (EIO) as well when an earlier
write was lost to a damaged record of its file and no fsync has said so; that fails one request, and
what is left is saved by it. The commit has two halves. If the first one, which writes the files' data out,
fails, for a disk that refuses the write or has no room, nothing is wedged: the data stays in the daemon,
the answer is that error, and the next `halt` tries the same again. If the second one fails, the pool is
wedged and takes no write any more: each later `halt` is answered EROFS. A daemon that serves the pool
read-only has nothing to save, and stops.

A stop there does not wait for its clients, of which the root's mount never leaves (Stratum's plan, row
T0.60). A connection has one descriptor and no half-close, so the worker that waits for its client's next
request is left waiting; it touches nothing of the daemon's. The requests in hand have two seconds to
finish and be answered, the one that wrote `halt` among them, and what served each client is ended by the
stop itself.

## 7. `power-key`

A driver bound by the warden to the PL061 that the device tree's `gpio-keys` node names. It takes the
line, the polarity and the key from that node (I-15): the child whose `linux,code` is 116
(`KEY_POWER`). It binds nothing on a machine whose tree has no such key.

- QEMU holds the line high for a tenth of a second. The controller latches an edge whether or not the
  interrupt is enabled, so the driver sets the edge, then reads the latch before it clears it: a press
  while the machine was still starting counts, and is carried out when it is up.
- It keeps `/ctl/power` open for writing and polls it, for a shutdown that somebody else began.
- Either way it carries the shutdown through itself (section 5). A press during that time changes
  nothing. If the machine stays on, the console says what the next press will do, and the driver waits for
  it. Once a shutdown has begun, only the button brings another try. While none has, a shell may still
  begin one.

**The uConsole's button cuts the power by itself.** Held for about six seconds it ends whatever runs, with no program of ours, and the unit
stays off (seen once, 2026-12-30: the operator's estimate, and a film of the HDMI output). That is a power cut, for which section 10 is
there, and no shutdown. A short press reaches nobody yet.

**On a machine without a button it keeps the shutdown alone.** `fshalt` asks for a keeper, and where nobody can read the button yet (the uConsole's
hangs on its power chip) there would be none. The warden starts the same program there under the name `thylacine,shutdown`, which no node of a tree
can ask for, with `CAP_POWER` and `CAP_TCB_DIAL` and no hardware at all; the driver refuses to start with any. A program's request is carried through as
above. Nobody can insist there, and vote M133 wants a person who does. So a save that fails is tried again after a minute, then after two, up to once an hour, and the
machine never goes on without one that could still be made. The console says each time that whoever cuts the power loses what is not saved. An answer that does not
come is waited for without a bound, and the console says the same at the same pace. What a file server took with it when it ended is lost already, and so is what one
holds that can save nothing more: no later try can end otherwise. That is said, and a minute later the machine goes. On a card that is the usual end of a write that
failed: the card's server says yes to no flush after it, and the pool then takes no write until the machine has been started again.

It serves no name (`serves = "none"`), so the warden gives it no right to post one. Nobody holds a
connection to it either, so the warden starts it again when it dies, within the budget it has for the
compositor (COMPOSITOR-SUPERVISION.md section 3), and stays resident for that on a machine without a
display too.

## 8. Bounds and failures

| What | Then |
|---|---|
| a program that does not end | the kernel ends a process at its next return to user mode and wakes every sleep on that way but one: its last close waits for the server of the file. The second `hangup` ends that wait too |
| a home's server that does not end | its login ends it after 10 seconds; at 15 seconds the shutdown goes on |
| a last write that the kernel still sends | N stays above 0; 15 seconds, then on |
| the file server does not save, for any reason | the console says why; the machine stays up without logins. The next press tries again, and if that fails too, off without the save |
| an earlier write was lost, or one write to the disk failed | asked again at once; if that saves, on, and the console says it |
| the file server does not answer | 30 seconds, then the console says so; its answer ends the machine in order, and a press ends it without the save |
| there never was a file server | nothing is left to save, and on. The driver starts before the file server, so it looks when it starts, when the machine is up, and at each try |
| there was one, and it came and ended between two of those looks, before the machine was up | it is taken for one that never was: the console says that nothing is left to save, and the machine goes. What it had not saved was lost when it ended, so only the message is wrong. The last such moment is the one between the end of the start and the look that follows it |
| there is none, and the driver was started when the machine was up already | it cannot know whether there was one: the console says that what one had not saved is lost, and the next press ends the machine |
| the file server ends without an answer, before it is asked or after | the console says that what it had not saved is lost; the next press ends the machine |
| a panel of the trusted path is open | the sessions are ended at once; the lines wait until the panel is over, for a minute at most, and the next steps with them |
| the file server does not end | 20 seconds, then on: what the commit covered is safe |
| the driver dies | the warden starts it again, and it finds the state closing and goes on; it does not know what the file server has answered, so one that had saved and ends then is said to have given no answer |
| neither PSCI nor a power block that the kernel knows | the console says that the machine can be switched off by hand |
| there is no button | every "next press" of this table is a new try after a while, and none goes on without a save that could still be made. Where nothing can be saved any more, the machine goes a minute after it has said so. An answer that does not come is waited for, and the console repeats what cutting the power costs |

The Mac app has its own bound over all of it (MAC-RUNNER 4.4).

## 9. Left out

- A warning to the user's programs before they are ended.
- The system's services are not ended. What one of them has written to a file that it still holds open,
  and has not synced, may be lost, as when the power is cut. Corvus syncs what it keeps.
- The power button of a board whose key hangs on another controller (its shutdown is kept, section 7); suspending.

## 10. When nobody shuts the machine down (voted 2026-12-28, dec-2026-12-28-on-the-disk-in-six-seconds)

A battery that is empty and a plug that is pulled ask nobody. Until now a program's `fsync` alone put a change on the
disk, besides memory pressure and an orderly end: a file closed 115 s before the machine was killed came back with
14.4 of its 20 MB, and one closed 25 s before was not there. Nothing was damaged, for a commit of Stratum's is whole or
not there at all. The question is only how much of the last work is missing.

**The promise.** What a program has written is on the disk about 6 seconds later, synced or not: up to 1 s in the
kernel, up to 5 s in the file server, and the commit itself. A program that needs to know calls `fsync`, as ever.

| Where a change waits | Until now | From here on |
|---|---|---|
| the kernel, a file's small appends (up to 256 KiB per open file) | until the file is closed, synced, full, or looked at through another open | 1 s after the oldest of them (LARDER-DESIGN 12.7) |
| Stratum, its buffer and the trees in memory | until somebody syncs, or room is short | 5 s after the oldest change that no commit holds, or sooner when the changes need half of the room that is left for metadata, or 128 MiB of it, and up to a quarter of the time sooner when more than 64 files wait (Stratum, SPECIFICATION 6.4) |
| a program's own buffer | its own business | the same |

**Why the oldest change and not the last.** A log that gets a line each second would put the save off for ever.
Counted from the oldest, a pool that nobody writes to is not written to either, and the disk of an idle machine rests.

**What it costs.** A commit writes about 124 KiB at the least, with two flushes of the disk. While somebody writes all the time that
is one each 5 s; it is the number to look at on an SD card, whose cells wear out. The seconds can be set for that:

**A word on the kernel's command line**, `thylacine.commit-interval=S`, whole seconds from 0 to 86400. joey hands it to the
pool's server; the system's own disk is read only and has no use for it. Without the word it is 5. With 0 nothing is saved by the
clock, in the server or in the kernel, and joey says so in one line at the start: that is for the tests that have to
show that a shutdown saves (`ls-power`), and for whoever wants the old behaviour. A word that is no such number, or that stands there
twice, is said on the console and 5 stands: it is the safe side, and no reason not to start. The kernel and joey read the word by one rule, and a host
test runs both readers over the same lines (`tools/test-joey-disks.py`).

**What a power cut shows in the tests.** A scenario that cuts the power to see that a program has synced would pass by the clock alone. Those run with the word at 0
(`lc_saves_when_asked`); `ls-power-cut` shows the clock itself, with a first start at 0 where the same line is lost.

**What fails.** A save by the clock that fails is tried again after 1, 2, 4 and up to 16 intervals; the next `fsync` hears of
lost data as before, and the shutdown's own save (section 5) is unchanged. A pool that is wedged says so once.

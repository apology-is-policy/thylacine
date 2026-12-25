# Powering off

Status: BINDING. Votes M12, M16 (2026-11), M124 and M125 (operator, 2026-12-24). What is built, and
what is not yet, is in section 9.

How a running Thylacine is shut down in order: who may ask, who does it, what is ended first, and
when the power goes. `docs/MAC-RUNNER.md` 4.4 has the Mac app's side (Quit).

## 1. What is decided

- **Power is a file** (vote M16). The kernel alone can switch the machine off, through PSCI. It does
  so when `off` is written to `/ctl/power`. Everything orderly is done before that by a program,
  `fshalt`, that anyone can read. Plan 9 does the same: `fshalt(8)`, and `reboot` in cons(3).
- **A right of its own** (vote M124). The file opens for writing to a holder of `CAP_POWER`, or of
  `CAP_HOSTOWNER`. `CAP_HOSTOWNER` alone would shut the power button out: it is elevation-only, so no
  program that the system starts can hold it. Admitting the system identity instead would let every
  service end the machine, which I-22 is there to prevent.
- **Every login session ends first** (vote M125). A program's unsaved work is lost, as at a logout.

## 2. The right

`CAP_POWER` is bit 15 and fork-grantable. It goes kernel -> `joey` -> `warden` -> `power-key` ->
`fshalt`, and nowhere else: `LOGIN_CAPS`, a session's mask and every other driver's manifest leave it
out. A manifest names it as `caps = ["power"]`. It confers nothing but the words of section 3.

`fshalt` also has to reach the file server's control tree, so `power-key` and `fshalt` hold
`CAP_TCB_DIAL` (`caps = ["power", "tcb-dial"]`). `fshalt` holds no hardware right.

## 3. `/ctl/power`

Writing takes one word or two, whole in one write; anything else is `EINVAL` and does nothing.

| Written | Does |
|---|---|
| `hangup off`, `hangup reboot` | begins the shutdown (section 4) and keeps which of the two it ends in. The first asker's choice stands. Asking again ends what is there still, and no longer waits for a program that hangs in its last close |
| `off` | PSCI `SYSTEM_OFF`, at once |
| `reboot` | PSCI `SYSTEM_RESET`, at once |

The right is asked at the open and again at each write, of the process that writes: a descriptor
passed on gives nothing. A refusal is `EACCES`. `off` and `reboot` do not ask whether a shutdown has
begun, as Plan 9's do not. A machine without PSCI answers `EOPNOTSUPP`.

`hangup` from a process that has `CAP_HOSTOWNER` and not `CAP_POWER` is a request to somebody else:
it will be ended with its own session. So it answers `EOPNOTSUPP` unless a process with `CAP_POWER` has
the file open for writing, which is how `power-key` says that it will carry the shutdown through.

No program can make that request today. `CAP_HOSTOWNER` does not pass to a child (I-2), so a `fshalt`
that the host owner's shell starts does not have it, and the write asks the process that writes. How a
person at a shell shuts the machine down is open (section 9).

Until `joey` has said that the start is over (`SYS_BOOT_COMPLETE`), `hangup` answers `EAGAIN` and ends
nothing: the file server would be stopped under a `joey` that still needs it, and an init that fails
its boot is an extinction, not a machine switched off.

Reading is open to everyone and gives one line: `starting`, `open`, `closing off N` or
`closing reboot N`, where N counts the homes that are not taken down yet (section 4). `poll` reports the file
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

N of section 3 counts the logins (the holders of the session factory's role) that have a child, and
the servers of homes whose login is gone. A login has a child from the moment it starts the home's
server until it has unmounted the home and reaped it. At 0 every home is taken down, and none is put up
any more. N can still rise for a few seconds after that: a child whose identity was refused is its
login's child until the login gives up on it. It has run nothing and holds no home. And a home's server
that never got its client, because its login gave up or died before, counts for as long as it waits.

`joey` reads the state before it offers a new login prompt, and offers none when it is closing.

## 5. `fshalt`

Without an argument from a shell of the host owner's, it writes `hangup off` (`-r`: `hangup reboot`)
and is ended with its session. `power-key` sees the state change and does the rest.

As `power-key` starts it (`fshalt -k`), in this order:

1. It opens `/ctl/power`. After step 4 no file can be opened through the root.
2. It writes `hangup off`, unless the state is closing already. A machine that is still starting is
   waited for first, without a bound: its start ends or fails by itself.
3. It waits until N is 0, for 10 seconds at most. Halfway it writes the `hangup` once more, for a
   program that hangs in its last close (section 4).
4. It reads the daemon's pid from the file server's `halt` file and writes `halt` to it (section 6). The
   answer comes when everything written so far is on the disk. It then waits for that process to end,
   for 20 seconds at most. A machine whose file server is gone has nothing left that could be saved:
   it says so and goes on. Gone means that neither `/srv/stratum-ctl` nor `/srv/stratum-fs` is there.
   The kernel takes both names away when the process ends, its last commit done, and nothing takes them
   before. A server that ends while it is asked gives no answer, so this is looked at after a failure.
5. It writes `off`, or `reboot`.

Each step says on the console what it does. A wait that runs out says so and the shutdown goes on:
what step 4's answer covers is safe, and a machine that never switches off is worse than a daemon that
did not end in order. If the `halt` itself is refused or not answered, `fshalt` stops there, says so
and ends with an error: not everything is known to be on the disk, and it is a person's decision to cut
the power. The next press tries again.

Two refusals say more (section 6). One that comes of a write lost earlier has saved all the rest, and
that write cannot be brought back: `fshalt` asks once more at once, and when that is answered well it
says what happened and goes on. After a commit that failed on the disk the server can save nothing
more, now or later: `fshalt` says that, and no further press can change it.

`fshalt` is in the initial `/bin`, so none of its pages comes from the file server it stops.

## 6. The file server

Stratum's `/ctl` has a file `halt`, for the system principal alone (`--system-uid`, as the two key
verbs). Reading it gives the daemon's pid. Writing `halt` commits the pool, answers, and then stops the
daemon as `SIGTERM` does: no new connection, each request in hand finished and answered, the last
commit, the unmount, the exit. A commit that fails is the write's error, and the daemon goes on.

The answer covers every write that was answered before. So it is an error (EIO) as well when an earlier
write was lost to a damaged record of its file and no fsync has said so; that fails one request, and
what is left is saved by it. A commit that failed on the disk wedges the pool, which then takes no
write any more: each later `halt` is answered EROFS. A daemon that serves the pool read-only has
nothing to save, and stops.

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
- It keeps `/ctl/power` open and polls it, for a shutdown that somebody else began.
- Either way it starts `fshalt -k` and waits for it. A press during that time changes nothing. If
  `fshalt` ends with an error, the driver says so and waits for the next press.

It serves no name (`serves = "none"`), so the warden gives it no right to post one. Nobody holds a
connection to it either, so the warden starts it again when it dies, within the budget it has for the
compositor (COMPOSITOR-SUPERVISION.md section 3), and stays resident for that on a machine without a
display too.

## 8. Bounds and failures

| What | Then |
|---|---|
| a program that does not end | the kernel ends a process at its next return to user mode and wakes every sleep on that way but one: its last close waits for the server of the file. The second `hangup` ends that wait too |
| a home's server that does not end | N stays above 0; 10 seconds, then on |
| the file server refuses the commit | `fshalt` stops and says so; the machine stays up without logins |
| an earlier write was lost | asked again at once; then on, and the console says it |
| the pool is wedged | as a refusal, at every press: a person cuts the power |
| the file server ends while it is asked | its names are gone: nothing is left to save, and on |
| the file server does not end | 20 seconds, then on: what the commit covered is safe |
| `fshalt` or the driver dies | the warden starts the driver again, which finds the state closing and goes on |
| no PSCI | `fshalt` says that the machine can be switched off by hand |

The Mac app has its own bound over all of it (MAC-RUNNER 4.4).

## 9. State

Built: the right, the file and the walk (sections 2 to 4, the kernel's part). Not yet: Stratum's
`halt`, `fshalt`, `power-key`, `joey`'s part of section 4, the app. Until then nothing holds
`CAP_POWER` but `joey`, which gives it to nobody.

Open, for the operator:

- Section 7 has the driver start `fshalt`, and invariant I-34 lets no process with a hardware
  allowance start another. Sections 2, 5 and 7 are settled anew with the answer.
- Which right a person at a shell gets to shut the machine down with. The first form of `fshalt`
  (section 5) needs one that passes to it, and `CAP_HOSTOWNER` does not. The proposal is that
  `imperium` confers `CAP_POWER`.

What the kernel does is the same with either answer to the first. The second may add to it.

Not in this version: a warning to the user's programs before they are ended; the power button of a
board whose key hangs on another controller; suspending.

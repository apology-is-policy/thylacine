---
id: sub-kernel-power
type: sub
parent: moc-kernel-boot
title: "The end of the machine — /ctl/power, the sessions' end, and PSCI's two calls"
code:
  - kernel/power.c
  - kernel/include/thylacine/power.h
  - arch/arm64/psci.c
  - arch/arm64/psci.h
  - kernel/test/test_power.c
  - arch/arm64/bcm2835_pm.c
  - arch/arm64/bcm2835_pm.h
  - tools/test-bcm2835-pm.py
audit: hard
guarded-by: []
validated-by: [prose]
locks: [lock-proc-table]
hazards: []
abis: [abi-caps]
design: ["docs/POWER-DESIGN.md"]
created: 2026-12-24
updated: 2026-12-27
---
## Purpose

The two things about switching a machine off that no program can do: ending every
login session at once, and asking the firmware for the power. Everything between
them (homes unmounted, the file server stopped) is the work of the power button's driver
([[sub-shutdown]]). This file has what the words of `/ctl/power` do; the leaf itself
is [[sub-kernel-devctl]]'s, and the walk over the processes is in `kernel/proc.c`.

`arch/arm64/psci.c` also has the calls that start CPUs, which
[[sub-kernel-boot-sequence]] uses.

## Contract

`power_write(p, buf, n)` takes one whole word, with or without a newline after it:

| Word | Does |
|---|---|
| `hangup off`, `hangup reboot` | `proc_sessions_close`; the first caller's end stands. A second one also forces the last close of what the first has ended |
| `off`, `reboot` | PSCI `SYSTEM_OFF`, `SYSTEM_RESET`, or without PSCI the board's power block, at once; returns only if the machine is still there |

| Refusal | When |
|---|---|
| `EACCES` | `p` holds neither `CAP_POWER` nor `CAP_HOSTOWNER`. Asked at the open (`devctl_open`) and at each write, of the process that writes |
| `EINVAL` | any other text |
| `EAGAIN` | a `hangup` before `SYS_BOOT_COMPLETE` |
| `EOPNOTSUPP` | a `hangup` by a caller that will be ended by it, while no keeper has the file open; `off` or `reboot` with neither PSCI nor a power block that we know |

`power_format` gives `starting`, `open`, `closing off N` or `closing reboot N`, N by
`proc_sessions_left` and `p9_closer_jobs_left`. `power_poll` reports writable once the machine is up and
readable once it is closing.

A **keeper** is an open for writing by a holder of `CAP_POWER` that goes on when the sessions
end (`proc_outlives_sessions`: no login started it, and it is the system's). It is counted at the
open and uncounted when the last reference to that open goes, so a driver that dies
is no keeper from its exit on. The right alone makes none: an imperium gives it to programs of a
session (vote M132), and a user's program outside every session is ended by the walk's second rule.
The open also sets `PROC_FLAG_POWER_KEEPER` on the process, for good: the console shows what such a
process says through `SYS_PUTS` on the screen too ([[sub-kernel-cons]]), and nothing else reads it.

## Mechanism

### Without PSCI, the power block of a Raspberry Pi

Such a board has no PSCI unless somebody loads one. `bcm2835_pm_end` (2026-12-28) ends it with the
watchdog of its power block, `brcm,bcm2835-pm-wdt` in the device tree: the partition to start
from into `RSTS`, ten ticks (0.15 ms) into the counter, and last "reset everything" into `RSTC`. Every
write has a password in its top byte or is ignored. For `off` the partition is 63, all six of its bits, which
firmware takes for "halt". **Halted is not off**: the rails stay on until the board's power
controller cuts them, which is a driver program's to do. The bits that say why the machine started last stay as they
are. If the machine is there a tenth of a second later, `off` answers as when PSCI refuses.

**A tree that asks for HVC on a machine that was entered at EL2 has no PSCI** (2026-12-28): the hypervisor it counts on was
the kernel itself until it left, so the call would end in `el2_vectors` ([[sub-kernel-boot-entry]]). `psci_init` says so in a line.

It is looked for only where there is no PSCI, and the banner says then what ends the machine, or
that nothing does. The kernel holds its registers ([[sub-kernel-content]]'s generator is held
likewise): whoever has them can end the machine without `CAP_POWER`. The switches of the graphics unit's
power are in the same page, so a driver of that unit will have to ask for them in another way.

`tools/test-bcm2835-pm.py` drives it against a block that is made up, with 19 faults to plant.
`tools/board-boots.py --ends` asks QEMU how the machine ended, over a kernel built with
`THYLACINE_FAULT_TEST=machine_off` or `machine_reboot`, which writes the word to `/ctl/power`'s code as the kernel itself.

### The sessions' end is one walk under one lock

`proc_sessions_close` sets the state and walks the process table in one hold of
[[lock-proc-table]]. `proc_arm_session_hangup`, which makes a process the leader of a
login session, reads the state under the same lock and refuses once it is set; its
caller in the spawn then ends the child before its first instruction. So a session is
either refused or found by the walk. A child being forked meanwhile is linked under
that lock too, and a parent that is ending may not fork.

`proc_spawn_identity`, through which every spawned child takes the identity its spawner
chose, refuses in the same way (`fail-closing`). Without that, a login that had the
passphrase but no child yet would start a home's server behind a count that already
read 0. The system's programs are not affected: a spawn cannot name the system's
identity, a child has it by inheritance, so the warden can start a driver again.

The walk ends, with the hangup note:

1. every armed session leader, whatever its principal. Its own death ends the rest of
   its session ([[sub-kernel-death]], the arm-6 hangup);
2. every other process whose principal is not the system's, except the server of a
   user's home. The ended programs still write through it as their files close, and its
   login ends it after them.

The first rule is asked before the second, because a leader is armed before it takes its
user's identity: between the two it is a system's process that is to become a user's.

The home's server is known by `PROC_FLAG_HOME_SERVER`. `proc_spawn_identity` sets it, at
the birth, on a login's child that may post a service and leads no session. The mark is
not derived at the walk from whose child a process is: a login may die before its
session, and then init is the server's parent; and a login has another child that runs
as the user, `aurora-push`, which reads files the user chose.

The first walk ends with `proc_group_terminate`, which leaves a program its last close.
That close may wait for a server that will never answer ([[sub-kernel-death]]), so a
walk that finds the machine closing already uses `proc_group_kill`, which forces it. The
staged run then goes to the closer ([[sub-kernel-ninep-client]]). That is a run for a file of the
system's, since a home is attached strictly. Nothing else holds the count for it, so N has the closer's
unfinished jobs in it: without them the file server would be asked to save before the run had reached
it. The run is lost if the server refuses it or is gone.

A login is a holder of the session factory's role (`proc_may_create_srv_registry`).
init holds that role as well, to confer it, and is the parent of every orphan; so init
is excepted, or it would count as a login with a session for as long as it has a child.

`proc_sessions_left` counts the logins that have a child, each marked server whose
parent is no login any more, and every process that has been ended and is still alive. A login has a child
from the moment it starts the home's server until it has unmounted the home and reaped it. The first two
kinds do not overlap, so a home is counted once. The third is for a program that has let go of the home and
still closes a file of the system's. It hands what it held back to the closer before it is a zombie, so N
reads the processes first and the closer's jobs after them. At 0 no home is up, and none is put up any more. A login whose
server was started before the hangup may still mount after it, but it has that child all
the while. The count can rise from 0 for a few seconds: a child refused with
`fail-closing` is its login's child until the login gives up on it.

### The last lines reach the wire

`off` ends the machine with whatever the console's ring still holds, and that is where
the driver's last line lies. So `finish` puts its own line behind that as one push
(`tell`, with a `cons_diag_line`), empties the ring (`cons_kernel_flush`,
[[sub-kernel-cons]]) and waits for the UART. Other programs still write then: init tells
of the file server's end. With `uart_puts` past the ring their bytes got in between the
kernel's (2026-12-27, once in some 40 switch-offs). `tell` takes no writer role, since the
wait for that has no bound. So its line can stand between two chunks of a program's write
(512 bytes, or fewer up to a line's end). Nothing that goes through the ring can stand
inside the line; an extinction on another CPU writes past the ring and can.

A full ring is no sign that nobody reads: a program that has just written much leaves one on
a slow wire. So `tell` waits for room (`cons_diag_line_say`), which the console keeps for the
line as it comes free. A program that goes on writing takes none of it, nor does the echo of
what is typed, and the line is in as soon as the wire has taken as many bytes as it has.
After the line the wait goes only as far as the line itself, whatever is written behind it.

Each of the two waits, for the room and for the wire, ends after two seconds. At 115200 baud
a full ring takes 0.7 s, so all of it is out. Below some 41000 baud a full ring takes longer
than that, and then the power goes with the rest unsent, the kernel's line included. So the
firmware is called some four seconds after the word at the latest, and a refusal is told
within two more. A wire that lets nothing go in a whole wait has no reader, and is not waited
for again until something goes. A line for a ring that is full is lost then, and counted.
Between two looks at the wire, 50 ms apart, other threads get the CPU.
What an open episode ([[sub-kernel-cons]]) still keeps back is not in
the ring and is not waited for. The witnesses are `power.words` for a wire that nobody reads
and `power.slow_wire` for one that is read slowly, behind a full ring too, one that
programs write to all the time, also when they take each byte of room in a full ring, and
one that would need four seconds. `cons.line_waits_for_its_room` and
`cons.line_on_a_wire_that_stands` have the line by itself.

### Why a hangup waits for the end of the start

The file server would be stopped under an init that still needs it. An init whose
start fails is an extinction, and an extinct machine is not switched off. The state
`starting` says so to a reader, and `power_machine_up`, called last in
`boot_mark_complete`, wakes whoever polls.

### Why a shell needs a keeper

A shell is ended by its own `hangup`. Without somebody who goes on, the
machine would stand there without logins and without being switched off.

## Data structures

`g_sessions_end` (`kernel/proc.c`): how the machine ends, written once, under the
table lock, and read with acquire anywhere. `g_power_keepers`, a count.
`g_power_waiters`, the poll list.

## Concurrency

The walk runs under [[lock-proc-table]] and takes under it what every group end takes: the
process's allowance lock and `threads_lock`, each thread's `wait_lock` and the lock of
the rendez it sleeps on; it also sends IPIs. `proc_spawn_identity` takes the table lock
and nothing under it. The poll list is woken after the table lock is let go.
`power_poll` registers first and looks second, and both writers of the state set it
before they wake the list, so no wakeup is lost ([[inv-i9]]).

`g_power_keepers` is read without a lock by a `hangup`. A keeper that dies just after
is the same case as one that dies while it carries the shutdown through: the warden
starts the driver again, and that one finds the state closing.

## Invariants enforced

- [[inv-i2]]: `CAP_POWER` is fork-grantable and only shrinks on the way down
  ([[abi-caps]]). One grant adds it, a propagating one, whose scope takes it from every descendant when it
  ends ([[sub-imperium]]).
- I-22: nothing is asked of the principal. The system's identity alone does not open
  the file for writing, or every service could end the machine.
- [[inv-i24]]: a session's end goes through `proc_group_terminate`, as every other end.
- I-26 is not asked, and need not be: this is the kernel ending sessions, as at a
  leader's exit, and only a holder of the right causes it.

## Error paths

`off` and `reboot` print a line before the call and another if the firmware came back.
There is no way back from closing.

A program that is to lead a session, started while the machine closes, ends before its first
instruction with `fail-session`, by either of the two ways a program is started, and has let its
file go by then (`power.no_session_starts`).

## Performance

One walk for a `hangup`, one for each read while it is closing. The driver reads twenty
times a second, for fifteen seconds at most.

## Prosecution

- **What the walk spares.** Each exception is a program that survives a shutdown with
  what it has not written. A new child of login that runs as the user, posts a service
  and leads no session would be marked and spared too, and so would such a child of a new
  holder of the session factory's role.
- **Every way to a user's identity.** One that does not go through
  `proc_spawn_identity` is neither refused nor marked.
- **The right at the write.** The open's check alone would let a passed descriptor
  carry the power.
- **Who is a keeper.** One that the hangup ends leaves the machine without logins and on. A new way
  to end processes at the closing has to be in `proc_outlives_sessions` too.
- **Order in `hangup`.** The keeper is asked before the state is set. The other way
  round, a refused request would leave the machine without logins.

## Seams

- A warning to the user's programs before they are ended.
- The power buttons of boards, and suspending.

## Caveats

- The host owner's half of the file has no caller: `CAP_HOSTOWNER` is elevation-only, so a program
  started from a shell that holds it does not have it. A person asks with `CAP_POWER`, from an imperium.
- A service of the system's is not ended. What it holds back in a file that it still has open is lost.
- A home's server whose login gave up on it, or died, before it had a client is spared and counted for as
  long as it waits for one. The server has a bound on that wait ([[sub-stratum-boot]]).
- A machine whose init never reaches `SYS_BOOT_COMPLETE` is not switched off by the
  button.

## Provenance
(generated -- incoming `touched` backlinks, newest first; never hand-written)

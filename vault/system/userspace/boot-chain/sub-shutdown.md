---
id: sub-shutdown
type: sub
parent: moc-userspace-boot-chain
title: "The shutdown — the power button's driver and fshalt"
code:
  - usr/power-key/src/lib.rs
  - usr/power-key/src/main.rs
  - usr/power-key/Cargo.toml
  - usr/fshalt/src/lib.rs
  - usr/fshalt/src/carry.rs
  - usr/fshalt/src/carry/tests.rs
  - usr/fshalt/src/device.rs
  - usr/fshalt/src/main.rs
  - usr/fshalt/Cargo.toml
  - tools/test-shutdown.py
audit: hard
guarded-by: [inv-i34]
validated-by: [prose]
locks: []
hazards: []
abis: []
design: ["docs/POWER-DESIGN.md"]
created: 2026-12-24
updated: 2027-01-01
---
## Purpose

`power-key` takes a running machine to switched off without losing what was written: it hears the
button, or sees that somebody else began a shutdown, and does the work in an order that anyone can read
in one file, `fshalt::carry`. `fshalt::device` is the machine that it does it to. `fshalt`, the program, only
begins one from a shell. The kernel's part is [[sub-kernel-power]].

## Contract

`fshalt [-r]` writes `hangup off` (`hangup reboot`) to `/ctl/power`, and is ended with its own session.
It needs `CAP_POWER`, which `imperium power` gives ([[sub-imperium]], vote M132).

`serve(machine)` carries every shutdown through that a press or a program asks for, and returns when the
machine is off, or with the error of a button that cannot be waited for. `carry(machine, who, before)` is one
try. It returns `Stays`, why the machine is still on: `Open`, nothing has begun; `Begun`, and nothing is lost;
`Unsaved`, a save failed; `Lost`, what is not saved is lost: the file server ended without a save, or, where there is no button, can save nothing more (`Unsaved::Never`); `Left`, it went on without one and the
firmware refused. `Stays::next` is what the console says of the next press, and `Stays::told` whether that line
said that another failure loses what is not saved. `Before` has what the next try needs to know: `told` (vote
M133), `served`, whether there was a file server at some look, never one, or whether nobody can know, and `saved`, that it has answered that everything
is on the disk.

`power-key` takes the warden's descriptor and says `READY` once it listens. On a machine whose device
tree has no power button on the controller it was given, it says so and exits 0. Bound to `thylacine,shutdown` it keeps the
shutdown of a machine without a button: it wants a descriptor without hardware and without a name, and refuses any other.

`Machine::button` is false there. Then `serve` waits for a program alone, and after a try that did not end the machine it
tries again by itself: after 60 s, then twice as long each time, up to an hour (`wait_for_the_next`). It never goes on without
a save that could still be made, for vote M133 wants a person who insists. Only after `Lost`, where no later try can end otherwise, does it go on at the next try, and that
is a minute away whatever the wait has grown to. On a card `Never` is the usual end of a write that failed ([[sub-cardfs]]: no flush succeeds after it, and the pool then takes no write).
A file server that ends during a wait cuts it short. An answer that does not come is waited for (`wait_with_nobody`), and the console repeats at the same pace what cutting the power costs.

## Mechanism

### carry, in order

1. The driver has `/ctl/power` open. Later no file can be opened through the root.
2. `hangup off`, unless the state is closing already. In the state `starting` it first
   polls for writable, without a bound. The first line, who asked, is said after the hangup: a line waits
   while a panel of the trusted path is open, for a minute at most, and the press is to act at once.
3. Read N every 50 ms until it is 0, for 15 s at most, which is past the 10 s after which a login ends a
   held home's server ([[sub-stratum-session]]). After 5 s write the `hangup` once more: that ends a program that
   hangs in its last close ([[sub-kernel-power]]).
4. Attach the file server's control tree from `/srv/stratum-ctl`, read the daemon's pid
   from `halt`, write `halt` there ([[sub-stratum-boot]]). The answer comes when the
   pool is committed. A thread of its own does that and hands the answer over. Then wait until the
   process is gone or a zombie, for 20 s at most, and one more pause of 50 ms: the pool's file is closed then, and on a
   card its server says how the slot did ([[sub-cardfs]]). The power would cut that line off.
5. `off` or `reboot`, whichever the state says.

What stops it: `/ctl/power` that does not read or refuses the hangup, and a save that fails. Then not
everything is known to be on the disk, so the machine stays on. A wait that runs out does not stop it.

`request` reads the answers to `halt`. EIO is asked once more at once: a write lost earlier fails one
request, which has saved the rest, and a disk may refuse one write and take the next. EROFS is a wedged
pool, which can save nothing more. A flush that fails wedges nothing and answers EIO or ENOSPC each time.

Every failure has one rule. The first time the console says why, and that another failure goes on without
the save. The next press asks again, and goes on without the save only if that fails too.

After 30 s without an answer the console says so, and that a press goes on without it. The answer is waited
for beside the button, without a bound: one that comes late ends the machine in order. That is so at every
try: a late save has not failed, so `told` does not cut it.

A line that says what the button does is followed by a pause of 50 ms and by forgetting the presses that
have come. The pause is for a press that the watching thread has not handed over yet.

It looks for the two services, `stratum-ctl` and `stratum-fs`, when it starts, when the machine is up (`Event::Up`: joey starts
the warden before the disks), at each try before the sessions end, and before step 4. The kernel takes both away when the server's process ends, and nothing takes them before.
If they were never there, nothing is left to save: it goes on. If they were there and are gone without an answer,
unasked, under the question or after a save that failed, what the server held is lost. That is a failure like the
others, but no other try can mend it, so the next press ends the machine (`Lost`). After an answer nothing can be
lost: it is not asked again, also if it hangs in its end and the firmware refuses.
A server that comes and ends between two looks of the start is taken for one that never was (`a_file_server_that_came_and_went_unseen`): only the message is wrong then.
A driver that is started anew on a machine that is up and finds none cannot know (`Served::Unknown`): it says so, and that is `Lost` too.
A driver that is started anew while the server stops after a save says that it ended without an answer: it has
heard none. One that is started anew after the server's end finds a machine without a file server.

Everything it says goes to the console, in lines that begin with `shutdown: `. The driver
lives in the initial `/bin` and runs in the namespace the drivers have, which is the
one from before the pivot. None of its pages, and no name it opens, comes from the
server it stops.

### power-key

The device tree names the button: under a `gpio-keys` node the child whose `linux,code`
is 116, and whose `gpios` is `<controller line flags>` with the phandle of the PL061
that the driver was given (I-15).

QEMU holds the line for a tenth of a second. The controller latches an edge with its
interrupt off as well, so `Latch::arm` sets the edge of the line's active level, and
clears nothing: a press from before the driver started is found by the first look.
`Latch::pressed` clears the latch and says whether it was set. The watching thread
drains it before each wait, so that the controller's line is low when it waits.

An interrupt handle cannot be polled. So one thread waits for the interrupt and writes
a byte to a pipe, and the main one polls the pipe and `/ctl/power`, for a shutdown that a
shell began. Once a shutdown has begun the file stays readable, so only the button is listened to. A try
that could not begin one leaves the file in the poll, for the shell that does.

## Data structures

`fshalt::{Job, State, End}`, all of `fshalt::carry` over its trait `Machine`, and
`power_key::{Button, Regs, Latch, without_a_button}` are the pure halves, with host tests that
`tools/test-shutdown.py` runs, and plants faults for. The name `thylacine,shutdown` stands once, in libdriver, for the warden and the driver. The tests of `carry` have a machine whose clock goes on where
something waits, a button that somebody presses after a line they name, and a file server that answers, fails,
is late, hangs, or can save nothing more and then says that to every question, as the real one does.

## Concurrency

The `Watch` (the registers and the interrupt) belongs to the watching thread alone, from
the moment it is started, and a pipe is all that it shares with the main one. The `Errand` belongs to the
thread that asks the file server. It shares two pipes and `answer`, under a mutex: the answer is stored
before its byte is written. One question is out at a time (`owed`), so a server that hangs is not asked twice.
An answer that came after it was given up is used if it is a save, and asked for anew if it is a failure.

## Invariants enforced

[[inv-i34]]: the driver's window and interrupt are the warden's grant, and it starts no process
(vote M131, [[dec-2026-12-25-shutdown-in-the-driver]]). That it goes on alone after `Lost` where there is no button is the operator's too
([[dec-2026-12-28-nobody-can-insist]]). It holds `CAP_POWER` and `CAP_TCB_DIAL`.

## Error paths

The watching thread ends the whole process when its interrupt or its pipe fails, and the
warden starts the driver again ([[sub-warden]]). A driver that starts while the machine
is closing finds `/ctl/power` readable and carries on.

## Performance

A shutdown takes a second or two, most of it the file server's commit.

## Prosecution

- **The order.** Each step takes away what the one before it needed.
- **The refusal at step 4.** A `halt` that failed must never be followed by `off`, unless
  asking again went through, there never was a server, or a person was told that the next failure goes on
  without the save and has pressed since. A press from before that line, and a driver that was started anew,
  have not been told. A try that came to no save takes the telling back, since its own line says less.
- **The way out.** Every state that a try can leave has a press that leads to the end, or, without a button, a try that does; or the machine can
  be switched off only from outside. A failure that is answered the same for ever, and an answer that never
  comes, are the two that did not have one.
- **The first look at the latch.** A driver that cleared it on its way up would lose the
  press that came during the start.

## Seams

- A button on another kind of controller.
- Nothing is said to the programs before they are ended.

## Caveats

- `device.rs` has no host test: it is the kernel's files, the file server and two threads. Its `FileServer` (the control tree's root, the daemon's pid, one `halt`) is used by the board's third program too, without `carry::request` and its second try ([[sub-board-owner]]). `ls-power.exp`
  drives it, with a disk that stops taking writes (`tools/qmp-fail-writes.py`), and `ls-power-session.exp`
  presses the button in a graphical session, on an image that has one. No scenario has a file server that
  hangs, and none has a pool that is wedged.

## Provenance
(generated -- incoming `touched` backlinks, newest first; never hand-written)

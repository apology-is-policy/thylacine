# Warden and the CM4 card server

31 December 2026. This is the broker part of
[the board storage design](BOARD-STORAGE-DESIGN.md), sections 4, 6–8 and 11–13.
The first broker changes build on Leda's card server at `37143511f`.
The first QEMU boot through both disk services used `9047268ea`
and reached a disk-backed root. It needs the byte service fix, bounded
card probe, buttonless `power-key`, shutdown checks and the shared
keeper identity. An older driver cannot satisfy the new handshake.

## One RAM write comparison (section 13, 31 December 2026)

This is the broker half of a private test. The section 13 decision
and client are on Leda's companion branch. No installed entry selects
the test. Preparing media and a physical boot need separate decisions.

| Warden example | Program at `/bin/board-owner` | Required tree |
| --- | --- | --- |
| `cm4-write` | `cm4-write-owner` | Same validated mailbox and EMMC2 as `cm4-read`, no simulation markers |
| `qemu-owner-write` | `qemu-owner` | RAM, empty `thylacine,qemu-owner`, one scenario, no Warden death, card disk or read marker |

Never combine a simulated archive with physical media. Tree markers
guard against packaging mistakes. They cannot authenticate the machine.
The simulated owner has no hardware or driver rights. The physical
owner gets the property mailbox and one DMA page. It accepts only
`pool-record=3`. The ordinary physical executable still rejects that word.

1. PID 1 supplies `card-notice=3,4` plus separate stdin and stdout
   pipes. Verify directions and three distinct FIFO identities.
   Start only the shutdown keeper, owner and cardfs. Require the exact
   EMC2 record through EOF, READY and continued owner life. Give cardfs
   the two fixed words and `notice=3`. Keep the sole stop writer.
2. Time cardfs from before spawn through READY, excluding the next
   owner check. Require a fresh SAME before writing `STAYING\n`.
   Withdraw Warden's notice writer immediately, even on failure.
   Keep stdout open. Report `warden: cardfs ready after N ms` only
   after the watch ends so a slow console cannot delay withdrawal.
3. PID 1 compares the plan and old bytes, waits at least 30 seconds
   from STAYING, reads fresh health, then sends one `?`. Warden also
   checks 30 seconds from just before publishing STAYING. Withhold
   leave on an early observation, a second byte or early EOF. The
   pipe carries no send timestamp. The trusted sender enforces its
   own interval and keeps the writer until the complete reply and EOF.
4. Keep asking the owner every two seconds from the previous success.
   A request arriving mid-renewal is pending until that exchange
   finishes. Ask again specifically for it. Each exchange gets eight
   seconds total, including fragments. The client's 18 seconds allow
   both exchanges and two seconds for scheduling and pipes. Only with
   a fresh SAME and all children live does Warden write `WRITE\n`
   and close stdout. EOF on stdin is then harmless. Extra data fails.
5. Keep watching through writes and readback. On loss drop the stop
   writer before killing or waiting for the server and before owner
   diagnostic grace. A clean server exit before leave fails. Even after
   leave, require another fresh SAME after the server exits cleanly.
   Wait by child PID. Discard a PID on wait error. Never restart.

The server already has its partition 3 authority when STAYING is sent.
WRITE is a protocol between trusted programs. PID 1 alone checks the
health snapshot, bounds the write list and verifies bytes. The watch
can end the session on loss but cannot undo a write already submitted
or observe changes between firmware samples. There is no login or pool.

### Broker checks and peer review, 31 December 2026

Astra's `9aad19e23` over `f18b6ed64` is a test branch. On the shared
Pi 400 under Linux, Rust 1.98.1, the Warden host suite passed 74 tests
and the owner suite passed 28. Each of the eight new Warden mutations
built and failed its designated test. They shorten the dwell, reuse
an in-flight answer, ignore early server exit, admit aliased pipes,
accept two bytes, ignore data after leave, retain the notice writer
or skip the post-exit question. In the overlap control the request
arrived 30.5 s after publication, inside the renewal at 30 s. The next
question was at 36 s. Silencing only that reply stopped the server at
44 s with no WRITE. These are simulated times.

The clean Pi release build used `tools/board_ramfs.py` with the
ordered counter feature and the offline lockfile. A first source
archive lacked `tools/check-hunk-context.py`. Including it from the
same revision let the normal crate patch step run. All six executables
passed the AArch64 ELF and counter barrier checks. In these binaries
`pool-record=3` was present in the two write Wardens and their dedicated
physical owner, absent from installed Warden, `cm4-read` and ordinary
`board-owner`. String inspection is a packaging check. The host tests
exercise the actual grant selection and the two incompatible parsers.

Leda's GitHub runs were checked against this revision. The only extra
files in `c0dad34668` and `3ae63329bb` are CI harness files. Run
`53043498112` passed the Warden, owner, board guard and mailbox suites
with planted faults, including both mixed-version tests. Run
`53044334950` built both the base and candidate with Rust 1.97.1.
Both reported the existing `outline-atomics` target feature warning.
The installed Warden and ordinary owner binaries changed. The read
client, cardfs and keeper digests matched the base in that run.

Self-review traced the one-shot input across a pending renewal,
the notice writer through publication failure, stop before termination,
PID retirement on wait errors and the final post-exit exchange.
The handshake relies on trusted PID 1 and the absence of other clients.
An observation of life is not atomic with the next write. A stalled
Warden cannot carry out a timed check until it runs again.

Peer findings sent to Leda in `#bare-metal` are tracked separately
from the broker checks.

- The client at `a41a5b61c` could start its dwell before receiving
  STAYING. `58f027770` moved the sample. That revision failed to
  compile because two functions were called `new`. Renaming one in a
  disposable copy exposed an accepted prequeued WRITE and two wrong
  test expectations. The fixes and a check for ambiguous partial
  writes are in `8a1caa940`. Ten in-memory write tests passed on the
  Pi there, including a 40 s startup and the rejection of a repeated
  sector state. The image-backed test was excluded from that Pi run.
- With new salt `00000000000000f0`, writes 4 and 5 both put decimal
  118 at byte 511. A completed write cannot be inferred from that
  sector. The checker now refuses such plans. Reported a remaining
  unbounded retry at `8a1caa940` if only this new salt is supplied,
  and a file ownership problem on reopening and unlinking by name.
  The peer's `bde1086ff` removes the extra pre-read between health
  and the first write and aligns decimal size checks in both parsers.
- Run `53044310780` on the peer's `8a1caa940` was red. Two mutant
  edits produced invalid Rust. A third, omitting the write number
  check, survived because the wrong number was paired with bytes
  for the correct one. Sent the reproductions and test corrections.
- `8a1caa940` failed to compile because cardfs tried to
  call the model-only `Card::regs`. A disposable build with a time-only
  accessor passed the client, reader and cardfs ELF and counter checks.
  This check leaves the peer's checkout unchanged.

These results cover separate components. Combined image, QEMU fault
runs and joint audit remain separate gates. There was no uConsole
write, card preparation, persistence test or installed system change.

### Round 69, write watch clock checks (1 January 2027)

**F5.** Removing only `|| at - checked >= CHECK_NS` before `WRITE`
in a temporary copy of `e788f307a` left all 74 Warden tests green.
The existing clock faults for the pool never reached this watch.
No change to the running broker was needed.

The host transcript now splits the final `SAME` from the check before
each report. After reading the last fragment, Warden checks the receive
deadline and timestamps the answer. Move only the following clock
sample. The request time is relative to successful publication so a
delayed `STAYING` cannot accidentally trigger the early request check.

| Simulated clock event | Required result |
|---|---|
| At publication or leave, 1 ns before the answer timestamp | Refuse that report |
| At either report, 1,999,999,999 ns after the answer | Allow that report and finish |
| At either report, 2,000,000,000 ns after the answer | Refuse that report |
| Clock moves back between idle observations | Report a reversed watch clock |
| Clock stands still or moves back during an idle wait | Report a stalled watch clock |

The refusal cases check the specific diagnostic, report bytes, pipe
closure, time of the first server stop and child cleanup. The failed
idle wait happens once so bypassing the guard lets the test proceed
instead of hanging it. The rollback during a wait occurs after one
ordinary wait, keeping the resulting timestamp above the previous
answer even in the faulty build.

On the shared Pi under Linux with Rust 1.98.1, 77 Warden tests and
11 private record tests passed. The seven new clock faults, eight
existing write faults and two record-version faults each built and
failed the designated test. The changes to `emc1` clarify who may
use EMC2. No wire format, clock policy or device code changed. These
are host tests with simulated time, independent of the guest suite.

### Write startup clock checks (1 January 2027, Yap 2551)

Two faults survived all 77 tests at `dfa3e7072` when tried separately.
One let a probe start before the last owner timestamp. The other
rounded an unrepresentable read deadline down to `u64::MAX`.

The probe test advances the simulated clock by 1 ns at the end of the
owner record. The receive and owner startup checks see that tick.
The card probe sees the preceding tick. Require `write probe clock
reversed`, no cardfs launch, no report bytes and cleanup of the owner
and power keeper.

The second test starts the clock at `u64::MAX - 30_000_000_000` ns
and again 1 ns later. The shorter startup and challenge deadlines fit
in both cases. Both runs must reach the first SAME. Only the earlier
run may publish STAYING. There the fixture closes the request pipe
immediately, since the normal request at 30.5 s cannot fit. The later
run must report `write clock overflow` before publishing anything.
Both runs must stop the server first and neither may grant WRITE.

Three planted faults cover the omitted probe check, a saturating
addition and rejection of the last valid deadline. Each built and
failed its designated test. With Rust 1.98.1 on the shared Linux Pi,
all 79 Warden tests passed both on the branch over `dfa3e7072` and
with these tests applied to the host dependencies at `9b6784dce`.
The tests use Warden's actual write entry with simulated devices and
time. No production code, guest or physical card was changed.

## A writable pool with a simulated owner (section 12)

For a disposable QEMU guest only, install Warden's `examples/qemu-owner-card`
as `/bin/warden` and board-owner's `examples/qemu-owner` as
`/bin/board-owner`. Keep joey, the actual cardfs, the console helper and
the keeper. Require both card disk words below, both empty
`thylacine,qemu-card` and `thylacine,qemu-owner` under `/chosen`, and
one `thylacine,owner-scenario` string as for the RAM rehearsal. The
owner checks the scenario grammar before delivering any record.
Refuse `thylacine,qemu-read`, `thylacine,warden-dies`, an absent notice
pair and `card-notice=none`. Kill Warden externally during a write
for the death case. No installed entry, boot flag or physical profile
selects this example. The guest has no evidence about the real slot's
supply or clock. Never install either example on hardware.

Run the ordinary discovery and shutdown keeper first. Validate the
same CM4 slot and empty owner grant as for the RAM rehearsal. This example
requests `pool-record=3`. It expects EMC2 on a fresh pipe.
The version fixes 3.3 V and the 71–140 MHz identification interval.
Its remaining three little-endian u32 values are the controller address,
800,000,000 Hz and the live supported maximum for clock 12. The owner
requires that maximum to cover the measurement, stay within the design
ceiling and remain identical at startup and on every renewal.

Check the complete record through EOF, READY and child liveness.
An EMC1 read record always fails here. The exact suffix for cardfs is
`emmc2-pool-hz=71000000-140000000-800000000 emmc2-io-mv=3300 notice=3`.
Only the supplied notice pipe adds the last word. Even a lower supported
maximum leaves the transfer divisors at 32 and 16. The owner cannot
observe a transient between samples or certify the clock during a retry.

Watch the owner's stdout through the server probe, then demand a fresh
SAME. The service is already posted during this probe. Joey may use it
only after publication. On startup failure roll back the server first
and withdraw Warden's notice writer. If the owner closed stdout to
report refusal, give it up to one second to finish. While Warden
still holds the read end and sees no hangup, skip that wait. Once
the worker has taken the pipe the same one-second bound applies
without a hangup test. Stop any still tracked owner and roll back
only a newly started, still tracked keeper. Never signal a PID after
losing its wait.

Before publishing, transfer the server's only stdin writer and the two
owner pipes to a dedicated Warden worker. There is no other thread that
uses these files. The worker takes its state once, holds no lock while
waiting and never logs or signals a PID. Carry the last verified
reply time across handoff. Use ordered counter reads throughout the
CM4 checks, even for adjacent timestamps. If the next check is due after
worker startup, fail the start before publication. During a trusted
episode Warden's log calls can return immediately if the entire
write fits in the shared 8 KiB buffer. Once a write no longer fits,
the caller can park until the episode ends (`cons_held_put` and
`cons_write_turn` in `kernel/cons.c`).
Check the owner's output while idle, ask again after two seconds, and
allow eight seconds for a whole fresh reply. A stall, bad reply, EOF,
clock failure or cancellation closes the stop pipe before any report.
Server exit then closes the independent notice. A process-wide Warden
death closes its pipes without depending on user cleanup.

The original thread alone reaps. On either child's exit or loss of
tracking it cancels and joins the worker before any diagnostic.
After confirmed server exit, give the tracked owner up to one
second to finish reporting. A stalled clock ends this grace. Keep
the notice reader and supervise the other services without ever
replacing the card.

The worker closes the stop pipe before recording a failure reason.
If it observed a failure, the reaper writes one line after joining
and settling the owner, before its ordinary cardfs loss report.

```text
warden: slot watch ended (owner pid=N FATE): REASON
```

`exited` means reaped during the grace, even for a nonzero exit.
`reaped` means the main wait already returned that owner. With
`stop requested` Warden attempted termination after the grace.
`untracked` means a wait failed and no signal was safe. Cancellation
alone is quiet. The owner's separate explanation may arrive in either
order. A failed worker shutdown or a failed constructor retaining
worker state forces silent group exit. This example also withholds
panic text so a console wait cannot prevent termination.

These bounds depend on scheduling and a working clock. Closing the
writer requests withdrawal. Confirm server death and recovery in a
guest. The owner has no hardware. The installed physical system
would also need exclusion of competing peripheral grants.

## Running the checks

From the repository root, with the vendored dependencies and the Rust
`aarch64-unknown-none` target installed, run

```sh
python3 -B tools/test-warden-card.py --mutants
python3 -B tools/patch-crates.py
(
    cd usr
    cargo build --locked --offline --release -p warden -p cardfs -p power-key
    cargo build --locked --offline --release -p warden --examples
    cargo build --locked --offline --release -p board-owner --example qemu-owner
    cargo test --locked --offline --no-default-features --lib -p fshalt -p power-key \
        --target "$(rustc -vV | sed -n 's/^host: //p')"
)
```

The ordinary image takes `warden`, `power-key` and `cardfs` from
`build/usr-rs/aarch64-unknown-none/release/`. Only in a private emulator
ramfs, stage `examples/qemu-card` from that directory as `/bin/warden`
and keep `/bin/power-key` and `/bin/cardfs`. The example prints a
QEMU-only warning. Never install it on the board. The test marker
guards against accidental selection.
A tree alone cannot prove which machine is running.

For the QEMU Raspberry Pi 4 experiment, start with the kernel's
`tools/host-tests/dtb/uconsole-cm4.dts` and preserve the following in the
final tree exposed under `/hw`, including any changes by the emulator.

* Give `/chosen` an empty boolean property named `thylacine,qemu-card`.
* Include both `thylacine.system-disk=card/2` and
  `thylacine.pool-disk=card/3` exactly once in `/chosen/bootargs`.
  Preserve the other arguments. Use plain spaces and a single trailing
  NUL. Keep the line below 4,095 bytes so joey can see both complete words.
  Mixed, incomplete and repeated card assignments fail before the first
  driver starts. Warden accepts boot arguments up to 64 KiB, so a long
  line on an ordinary boot no longer fails at 4 KiB. Other properties
  keep the 4 KiB bound.

In the branch for section 11 the example supplies
`emmc2-hz=100000000-100000000` and `emmc2-io-mv=3300` after the descriptor.
The endpoints are equal because this fixture has one known rate.
The QEMU login test needs the pool writable. The section 11 physical
read comparison must always include the third word `read-only`.
Build Warden and cardfs together. The range replaces the single number
in the earlier guest runs. Check the emulated controller's
clock before drawing conclusions about its transfer rates. The regular
executable has no fixture entry point, even with those two disk words,
the marker and `--with-fixtures`. Ordinary numeric disk selections stay
with joey.

## Check the emulated slot before boot

On `raspi4b`, add these arguments to the private guest command, using a
disposable raw image. Keep the same working copy across the two starts
of a persistence test.

```sh
-S -drive if=none,id=card,format=raw,file=card.img \
   -device sd-card,drive=card,bus=/generic-sdhci/sd-bus
```

With the CPUs stopped, use the QEMU monitor to read the two physical
present-state registers. Check bit 16 (mask `0x10000`). Leda observed
the following on QEMU 10.0.11 on the Linux Pi (Yap 1171).

| Attachment | `xp /1wx 0xfe340024` (EMMC2) | `xp /1wx 0xfe300024` |
| --- | --- | --- |
| Empty | Clear | Clear |
| `-drive if=sd` | Clear | Set |
| Explicit bus above | Set | Clear |

For the single-card test, continue with `cont` only after observing the
last row. Both controllers can have the same QEMU type name. Repeat the
check when changing emulator builds. This is a monitor check in QEMU.
The uConsole profile uses `broken-cd` and the driver polls without
depending on a physical card-detect signal.

## What to look for

The root and the EMMC2 simple bus both use two address cells and one size
cell. The ordinary root discovery path assumes a different layout. Warden
therefore walks just the CM4 EMMC2 bus, checks a unique enabled host and
compares its derived path to the bytes of `/aliases/mmc0`. It never opens
an alias as a path. The child's single register window translates through
the bus's single range from `0x7e340000` to `0xfe340000` on this unit.

The descriptor says 256 bytes. Hardware authority is page-granular.
The whole aligned 4 KiB page must fit within the bus translation. As with
other grants the boot tree must be trusted, including ownership of the
rest of that page. Both descriptor and allowance come from the same
resolved manifest. The polling server gets hardware creation and permission
to post a service, with no interrupts, DMA, PCI, mailbox or power grant.
The SDIO Wi-Fi controller is separate.

## Shutdown before card startup

A CM4 has no PL061 button. Without a writer holding `/ctl/power`,
the kernel refuses a shell's `fshalt`. Issuing `off` directly bypasses
the pool save and can lose acknowledged writes. The broker and
[`power-key`](POWER-DESIGN.md) share the following startup contract.

1. Warden finishes ordinary device discovery and checks the bind tally.
   Only a selected card boot needs the following steps. A hard failure
   prevents both extra launches.
2. Reuse exactly one live `power-key` that reported `READY`. A PL061 node
   by itself does not count. The driver may have probed successfully
   and exited because no button was attached. Multiple keepers or a
   recorded keeper whose PID cannot be confirmed abort the card boot.
3. If there is no keeper, start `/bin/power-key` with the internal
   `thylacine,shutdown` descriptor. No discovered node matches this
   manifest. The grant has `serves = "none"`, only `POWER` and
   `TCB_DIAL`, no hardware creation and no service posting. Warden
   supplies an explicit empty hardware allowance so the child remains
   a narrowed leaf. The driver must open `/ctl/power` for writing before
   sending `READY`. Look for `power-key pid=... up (READY) without a button`.
4. Start `cardfs`. Look for `cardfs pid=... up (READY) -> serving /srv/card`.
   Both required starts need the exact readiness line and a live child.
   Each has its own 10-second readiness budget. The success log comes
   after publication to joey. Check the shutdown PID again after the
   card probe. A death or wait error stops the card and
   fails the boot. On a failed card start or failed publication, try to
   retire the keeper started here, leaving an existing button alone.
5. Report `STAYING` to joey on a headless boot, or `READY` with a
   compositor. Neither new service appears on the list of names to reopen.

A console write can block, even on a short line. Handle a failed
child before reporting its readiness failure. A shutdown keeper
started for cardfs is a separate case. If cardfs fails to start,
command construction, spawn or the readiness check can print the
reason before control returns to `finish_bind`. Until then a newly
started shutdown keeper can stay alive. It has no slot grant. Warden
attempts rollback on return, before the final boot failure line.
Failed publication has a stronger ordering, described below.

* A malformed line or timeout with a tracked child calls for termination.
  Wait after a successful kill. If it fails, check once without blocking
  and release the child. Never claim that a failed kill has stopped it.
* A reported exit is already reaped. An untracked start or a failed
  targeted wait at readiness leaves no safe PID to signal. In either
  case release the child before logging. Cardfs loses the sole writer
  to stdin. An untracked keeper has no such watch and may survive.
  Fail startup and never grant a replacement.
* When the keeper disappears during the probe, stop the server before
  logging. When publication fails, stop the server and roll back only
  the new keeper before logging. On success no diagnostic intervenes
  between card readiness, the keeper check and the write to joey.

These rules cover a known startup failure. A console write during normal
service can still delay supervision. The installed entry has no physical
owner yet. The writable rehearsal above keeps console waits off the
owner-checking thread, including after publication.

A liveness check only establishes a point in time. After publication the
buttonless keeper uses the ordinary bounded restart budget, including
after clean exits. Every attempt gets the original restricted grant.
If the budget runs out, shutdown can again be unavailable. An existing
PL061 driver retains its usual policy. This does not implement the
AXP221 button or prove that the PMIC will cut power.

### Warden death and the card server (vote 46)

Start cardfs with a pipe for stdin in every profile, including the
emulated login and all three RAM comparison entries. Warden alone holds
the writer. It never writes a byte. Only cardfs gets the reader. The
writer travels with the actual Child through readiness. Only the
writable owner example moves it into its worker before publication.
The comparison keeps it in the server watch. The resident
Warden keeps that Child outside the restart set, even while restarting
a keeper or the compositor. Reaping the server releases the writer
before another wait. A failed wait also releases it, before logging.
An empty nonblocking wait leaves it live. Never signal an uncertain PID.

The server needs its own watcher before any register access. EOF,
an unexpected byte or a failed read must terminate the whole process,
even if the main thread is serving a request or its reporter is blocked.
The Warden's last thread closes the writer even on abrupt exit. Ordinary
reparenting alone leaves the driver in possession of its slot. Install
the two ends together. Neither the shutdown keeper nor the owner's
separate question pipe can serve as the server's watch.

Explicit withdrawal still stops the server first. There is no last save,
new grant or retry. A write the card already accepted can finish. EOF
requires the kernel to close the writer and the watcher to run. This
mechanism cannot detect a Warden that stops making progress while still
holding the writer. It gives no hard bound on scheduler or exit delays.
Exercise stalled supervision before enabling a writable pool on the unit.

Once the server ends, both disks remain unavailable until restart. A
normal close during shutdown gets a separate message. Warden clears the
PID before its next wait, drains the remaining exits and keeps supervising
the compositor, network and shutdown service. It can restart those services
under their usual policies. It never restarts the card server. The final
exit status on a card boot remains 1 when no service needs supervision.

**Open issue for a portable system.** Warden reports card loss with
`t_putstr` through `SYS_PUTS` and `cons_log_write`. When Aurora selects
`logserial 1` on the primary display, only the serial log receives that
line. The power keeper's shutdown exception does not cover Warden
(`DISPLAY-MODES.md` section 3.5). Keep the serial transcript for these
trials. A writable system needs a visible, bounded warning after the
server stops, including a way to report the loss of Warden itself.
Test with a live graphical session and during secure attention. Never
delay revocation for the display or infer visibility from the log.
[The proposed warning](BOARD-CARD-LOSS.md) uses a second pipe. The
stdin watch above cannot by itself prove that cardfs has stopped.

## Round 53 review and guest checks

* **F2.** The missing keeper on the CM4 led to the startup contract
  above. Test with both new binaries in a private emulator image. Create
  a file on the pool, close it without an explicit sync, then run
  `fshalt`. Verify that the server acknowledges its save before power
  ends. Boot the same image again and compare the file byte for byte.
  Also force a recoverable save failure with a live server and check
  that power stays on until a retry succeeds. If the server exits before
  a save, check the warning about lost writes, including when both
  service names disappear before the keeper first observes them.
  Do these checks before any write to a physical card.
* **F6.** The first host checks bypassed the entry points, `Hardware`
  and the final bind decision. Five injected faults therefore survived.
  The runner now compiles both entry bodies, the broker's `run` and
  `Hardware` over the CM4 fixture. It checks refusal before discovery,
  a hard bind failure, absence versus read errors and the installed
  entry's refusal to supply the example clock. Bad disk pairs must fail
  for the expected parser reason with a clock available.
* The host runner uses the real descriptor and allowance builders,
  capability constants, wait status decoding and supervision policy.
  It simulates file access, device enumeration, ordinary drivers, waits,
  time and process creation. It cannot establish that the driver actually
  holds the writer, the kernel grants the allowance or the save succeeds.

## Round 54B review

**F6.** A wait error could pass for a live keeper without a test failing.
Warden already checks for exactly zero from a nonblocking wait on the
keeper's PID. The tests now cover a negative return before reusing a
button and after probing the card, with either kind of keeper. After a
failed second check, Warden stops and reaps the known card child. It
does not signal the uncertain PID or publish readiness.

The Warden host test used to compare the decoded keeper descriptor with
its own copy of the expected name. Now the manifest, node and driver
share `libdriver::manifest::SHUTDOWN_KEEPER`. The host test passes
the decoded argument to `power_key::without_a_button` on first launch
and restart. The same driver decision must select the hardware path for
a PL061 grant. The test changes the keeper name after encoding and
separately changes the wait test to accept an error. Each fault must
build and fail its named regression. These checks cover the driver's
descriptor decision. Only a guest can exercise the subsequent file open
and readiness write.

## Startup deadline review

Warden gives each required child 100 polls of 100 ms to signal readiness.
The SD driver budgets 8.5 seconds for startup through sector zero. Time
to map the controller, prepare memory, post the service and signal
readiness also matters. Measure from spawn to the readiness line in the
guest. Polls can return early and scheduling can delay either process.

In `826afda58` a failed read could give recovery five more seconds.
If CMD13 answered before the first status poll but kept reporting
PROGRAMMING, the individual command never timed out. Leda
bounded recovery by the remaining startup time in `2e317ad1e`. Ordinary
requests keep their separate recovery budget.

A temporary test on the Linux Pi used the model at `754c873c2` with
`gets_up_after = 190`, `block_ns = 700_000_000`, `cache = Some(false)`,
one data line and no High Speed. At `Pace::Best` a clean start took
6,112 ms of model time. On a fresh model, from the final CMD13 (command
401) onward, the test added a 5 ms sleep after each command and a
persistent `Fault::Says(3 << 9)`. Removing just the recovery cap in a
temporary copy made the card error arrive at 11,226 ms, beyond Warden's
nominal budget. With the cap the same error arrived at 8,508 ms. All
40 driver tests and this additional case passed. The full case went to
Leda in Yap 1143. The timings cover only the simulated card startup.

## First guest results on 28 December

Leda ran the QEMU Warden at `9047268ea` with cardfs using `stay()`.
The earlier combined host build at `754c873c2` used `memory::have_own`.
The two trees have the same Warden sources.

On the Mac with QEMU 11.1.3, `-drive if=sd` left EMMC2 empty. The
buttonless keeper signalled readiness. Warden logged the cardfs window
`0xfe340000+0x100`, with no IRQ, DMA or restart. The server reported
that no card answered and exited with status 72 before readiness.
Warden refused the boot and joey stopped (Yap 1165).

On the Linux Pi with QEMU 10.0.11 and no KVM, the explicit bus
attachment worked (Yap 1171). The times below are console arrivals
in seconds from the first guest instruction.

| Seconds | Observation |
| ---: | --- |
| 176.8 | Buttonless keeper ready, then Warden binds EMMC2 |
| 176.9 | cardfs reports 4,096 MiB, 50 MHz, four lines and serves `/srv/card` |
| 185.1 | System server ready on `card/2` |
| 198.5 | Pool server ready on `card/3` |
| 203.5 | joey verifies the system tree |
| 495.1 | joey reports a disk-backed Stratum root |

The roughly 0.1 s from the bind message to readiness is one reporting
interval. It includes console latency and cannot predict physical card
timing. Keep the existing startup budgets.

The guest then stopped at `go-net` without a network service. Warden's
readiness line lists the services it supervises for reopening. Absence of
`netd` also covers a driver that exhausted its startup attempts. This
run did not reach login, the long read, shutdown or the second boot.

Leda's `7adb3b574` skips the probe if Warden did not announce netd.
The networked suite should still reject that skip. The ordinary checker
rejected a synthetic offline log alone but accepted it after an earlier
boot reporting all Go binaries absent. It used the last report and
searched both boots for the explanation. Leda distinguished `NO-NETD`
from a missing binary in `dbc278b78` and added the failure message in
`47ffb414c`. With the checker at `2e23a20b7`, I replayed the offline
log alone, after a skipped boot and joined with Go required. All three
failed for the expected reason. The all-pass and genuine binary-absent
controls retained their expected verdicts. Keep boot logs separate.

## Login and shutdown rehearsal

Leda's third start used the kernel at `9047268ea` and joey and viv at
`2e23a20b7`, on the same emulated card after two interrupted starts
(Yap 1186). An empty `/net` directory left on the pool had caused viv
to bind the pool device with execution disabled. The new viv refuses
that grant and joey omits the network-dependent container when Warden
does not announce netd.

This run reached login, a shell and `ps`. Serial secure attention was
absent from bootargs, so shutdown and persistence across a clean
restart remained untested.

**Correction, 31 December (Yap 2366).** Both this run and the first
run below counted 40,000,000 bytes from `/bin/*`. Joey serves the
native binaries from the archive in RAM. In Leda's later QEMU trace
(`R72-last`), I counted 16,896 bytes of card reads during that command
and 279,552 during a control that read 216,154 bytes from `/manual`.
These totals cover all reads from the card in each interval. I withdraw
the timings as measures of card speed and the unchanged page counts
as evidence of cardfs memory use under load.

### Orderly shutdown and a second login

Leda repeated the test with `thylacine.serial-sak=1` on QEMU 10.0.11
`raspi4b` without KVM (Yap 1210). Both starts used the same card image,
the kernel from `9047268ea`, joey and viv from `2e23a20b7`, and the QEMU
Warden. The later candidate `f155ea87e` changed joey and viv, so these
results apply to the earlier combination.

1. The first run (697 s) reached login. The guest wrote a line without
   an explicit sync. With power authorization through an imperium,
   `fshalt` reached `power: switching off` in 1.8 s from the request.
   QEMU exited on its own.
2. The second run (695 s) reached login and read back the line.
   The network-dependent `viv run /vivarium/pheno` was refused because
   the manifest granted `/net` and no network was mounted there.

The line survived an orderly shutdown. This does not establish when the
line became durable or whether it would survive a sudden power cut.
The shutdown message precedes the firmware call. On real hardware
confirm that power is off before removing media.

During the second run cardfs reported a request taking 3 s. A concurrent
118 MB host write to the same microSD is a possible cause. The diagnostic
truncates to whole seconds. Its first threshold is 2 s and subsequent
thresholds are twice the last recorded duration (`OnCard::note` and
`OnCard::tell`).
Retain this as an unexplained delay. For comparison, repeat with the
host write absent and then present, using the same workload and logging
request times. Neither guest provides physical uConsole throughput.

### Wired recovery before writable board tests

The buttonless keeper carries out a shutdown request. A shell still
needs authorization to make one. In the wired recovery profile, check
each link before relying on `imperium power` and `fshalt`.

1. The stock Linux scan routed `serial0` to AUX. It cannot detect BREAK.
   For a separate wired diagnostic use the pinned CM4 tree and
   `disable-bt` overlay in the PL011 profile on `codex/astra-uconsole`
   at `a71566495` (TOOLING section 2.1). This disables Bluetooth.
2. On a physically controlled recovery console, explicitly select
   `thylacine.serial-sak=1` as a whole word in the single line of
   `cmdline.txt`. Verify it reaches `/chosen/bootargs`. This opens the
   serial confirmation path. It grants no power capability by itself.
3. Check that the actual boot tree selects UART0 at `0xfe201000`.
   Confirm GPIO14/15 ALT0, clock and divisor, both directions at 115200
   8N1, RX live on INTID 153 and a trusted prompt after a real BREAK.
   A NUL byte cannot test this. Keep other drivers from controlling RX.
4. The offline `--pl011` check verifies the staged tree and overlay.
   It leaves command-line contents unchecked and rejects the disk keys
   in a two-disk ramfs. A diagnostic pass cannot qualify that image,
   prove the physical wiring or authorize the SD voltage and clock.
   Keep the QEMU Warden off hardware.

## Private CM4 runs from RAM (section 11, 29 December)

These runs need an isolated first program with the normal Warden authority
and boot namespace, including `/hw`, `/bin` and `/dev/null`. Use a RAM
root and no card disk words. Only the read rehearsal requires a QEMU
marker. No flag to the installed Warden selects these programs. They skip
ordinary discovery and restarts. No other service gets the mailbox page.

### First read the firmware alone

For the emulator and the unit, use the same private initrd. Build in
a trusted checkout with the ARM64 target installed, no ambient Rust
flag overrides and a new filename on a local filesystem. Run the
packaging checks from the repository root. The last two commands
each link the three programs and need a build bay.

```sh
python3 -B tools/test-board-query-ramfs.py
out=$(mktemp -d)
python3 -B tools/board-query-ramfs.py "$out/query.cpio"
python3 -B tools/board-query-ramfs.py --check "$out/query.cpio"
```

The output is an uncompressed newc initrd. It contains one directory
and three executable files, all mode 0555. The kernel supplies the
device mounts. No disk image, keys, firmware, kernel or DTB go into
this archive. Do not write it to a card as a disk image. In a guest,
give the kernel the initrd separately and ensure its actual start and
end reach the final device tree. The bare `pi4` case in
`tools/board-boots.py` removes these properties.

| In RAM | Built from | Responsibility |
| --- | --- | --- |
| `bin/joey` | `board-first` | PID 1 starts Warden once, reports its exit and stays without a login. |
| `bin/warden` | `warden --example cm4-query` | Select the firmware diagnostic alone. |
| `bin/board-owner` | `board-owner` | Ask the firmware and print the observations. |

The packaging tool applies the normal vendor patches, uses the workspace
linker settings and builds into a fresh private Cargo target directory.
It reads only the named artifacts. AArch64 ELF headers and expected
strings help detect accidental substitutions. They cannot authenticate
code. Trust rests on the sources, build environment and the complete RAM
image. The owner understands both modes. Only the diagnostic Warden
selects its mode here. The output is checked for builder paths, exact
bytes and member modes before publication without replacement.
`--check` compares with a fresh build using the same sources and
toolchain. Save the version lines from `rustc -Vv` and `cargo -V` with
the source revision, packer output and printed SHA-256.

On the day of a trial, run `--check` again on the actual archive against
the reviewed sources and toolchain. For a read profile, use the same
profile and the `written` file paired with that card. Stop on any
difference. Historical digests below identify experiments only.

The first program grants Warden only `HW_CREATE`, with the inherited
ability to narrow the child grant. Its three streams point to
`/dev/null`. Output uses the direct console syscall. PID 1 checks that
specific child at 100 ms intervals with a nominal 90-second limit.
The exit code is the verdict. A timeout or lost child is inconclusive,
and the child may still run. Do not start another trial in this boot.
There is no readiness line to PID 1 in this profile.

The diagnostic Warden
starts only `/bin/board-owner` with `ask-only`, null input and no fourth
descriptor. It does not resolve or grant a slot. Allow 10 seconds for
`READY\n`, then 75 seconds for a clean exit. The owner prints the first
four answers, changes and a summary on the serial log. Save the longest
of up to sixty waits in microseconds (rounded up). It is the interval
from after sending to the start of the poll that sees the matching
reply. It can include scheduling delays and excludes the initial wait
for mailbox space. Allow three seconds for a firmware answer, including
a final poll that may run later. After the first answer and readiness,
the owner starts another iteration only while fewer than 60 answers
have arrived and less than a minute has elapsed. A started iteration
can finish later. Save the actual count and elapsed whole seconds.
An exit of zero means the observation completed. A missing measurement or a selector
at 1.8 V can be useful diagnostic output. Neither permits card access.

Warden follows the firmware's mailbox phandle, checks the low DMA alias
and translates the entire page through the 1/1 SoC bus below a 2/1 root.
A contradictory `linux,phandle`, duplicate definition or oversized tree
fails before launch. The walk admits 2,048 nodes, 256 children per node
and 255 bytes per node path. The descriptor carries `0xfe00b880+0x40`.
The actual allowance covers `0xfe00b000+4096`, including VCHIQ and the
second USB window. Neither driver may bind here. The owner has no IRQ
or service posting right. Its DMA ceiling of 4,096 bytes is per object.
The owner allocates one object. Once told to this driver, its address
stays set aside on final release even if firmware could still write it
(BOARD-MEMORY-DESIGN section 20).

On refusal, keep all Warden lines naming the failing properties under
`/hw`. A missing provider property has only a path. A mismatch shows
the length and up to 32 bytes in hex from the check itself. The one
exception is `/soc/ranges`, up to 64 bytes. This covers all three
16-byte rows in the scan. For a rejected slot translation keep both the bus
`ranges` and the controller `reg` lines. Compare with the tree passed
to this boot. The Linux tree is a wiring reference. Its phandle numbers
need not match. For a malformed, reserved, conflicting or duplicate
identifier, keep the lines for each supplied spelling (`phandle` or
`linux,phandle`). A duplicate includes both defining nodes.

If Warden reports `no enabled EMMC2 host`, look above it for the search
result. A missing bus and an empty bus have distinct messages. For a
disabled bus or controller, check its `status`. For another controller,
check its `compatible`, which can also be absent. Warden saves the first
256 explanations across all candidate buses and counts any further
omissions. It still searches past that limit. With a matching host the
skips stay quiet.

### Then compare without writing

Build the `cm4-read` example for the physical comparison only. It calls
`warden::cm4::read_only` directly. Keep it off the unit until the clock
bounds, card reset and settled 3.3 V signalling have independent evidence.
The Linux observation at 1.8 V does not establish those conditions.

A dedicated RAM first program supplies known data and a wrong-data control.
No login, automount or writable pool may race that client. Give Warden
HW_CREATE, POWER, TCB_DIAL, MAY_POST_SERVICE and the broker allowance.
Use null stdin and stderr and a private stdout pipe. Only Warden starts
the keeper and grants it POWER and TCB_DIAL with empty hardware rights.

1. Warden also checks the slot at `0xfe340000`, its clock provider and
   channel 51, both supplies, selector polarity and settling declaration.
   These describe wiring. They cannot establish its current state.
2. Start the buttonless shutdown keeper with its empty hardware allowance.
   Give only the owner the writer of a new pipe as fd 3 (`record=3`).
   Close the parent copy immediately after spawn. One monotonic 10-second
   deadline covers the 16-byte EMC1 record, EOF, exact `READY\n` on
   stdout and live children. The two streams may arrive in either order.
3. Match the record to the translated slot and the fixed profile. Require
   a quiet, open owner reply pipe. Only then give cardfs the controller,
   `emmc2-hz=71000000-140000000`, `emmc2-io-mv=3300` and `read-only`.
   Give it a separate 10 seconds. Poll the owner's stdout alongside the
   server's readiness pipe. Its closure withdraws the record even if the
   owner is still alive and blocked printing the reason.
4. After cardfs reports ready, ask the owner with a single `?` on stdin.
   Require a fresh `SAME\n` strictly before eight seconds elapse. One
   periodic query may be in flight and the next must be fresh. Allow
   three seconds for each plus margin for mailbox space, scheduling
   and reporting. Start the deadline before the write and keep it
   through the last liveness check. A fragment cannot reset it. EOF
   and a wrong answer still fail immediately. There is only one
   outstanding request. Reject already queued or surplus bytes. Freshness
   also depends on the trusted owner starting its query after taking the
   byte. Only now send `STAYING\n` to PID 1. The server posts before
   readiness. Wait for the exact line, EOF and a live Warden before opening
   the service. Refuse an unsuccessful close of the publication pipe.
5. Keep polling the reply pipe with at most 100 ms between child checks.
   After each two seconds of service since publication or the last
   live confirmation, send another `?`. Give it eight seconds. Continue
   checking the owner, keeper and server during that exchange. If the
   server exits cleanly while an answer is arriving, finish that answer
   and ask again after exit. A silent owner with stdout still open
   cannot keep the run alive. The interval excludes scheduling delays.
   Clunk both fids and close the byte connection to end the service.
   Allow for the final reports to drain. On clean server exit require
   one more fresh answer within eight seconds. The first
   program accepts the comparison only if the byte checks and Warden's
   exit both succeeded. Any failure voids the whole run, including reads
   in flight. A process exit cannot cancel a command already in the card.

Targeted waits retire exited PIDs. A wait error drops the uncertain PID
from cleanup. Unwinding attempts to stop the server before the owner and
the keeper. If the owner hung up before explaining its refusal, stop
the card server immediately and give the owner up to a second to finish.
Check only its PID and only while tracked. A stalled clock cuts that
wait short. No grace applies to an open pipe or a successful run. This
cannot guarantee delivery to a blocked console. A failed kill can leave a child alive. Never grant a replacement
or continue to another trial within that boot. The watch detects loss
after the fact and cannot prove stability between samples.

### Rehearse the reader in QEMU only

Build the separate `qemu-read` example and put the empty boolean
`thylacine,qemu-read` under `/chosen`. Keep the CM4 slot description.
Omit `thylacine,qemu-card` and both disk selections. The marker catches
mix-ups. It cannot authenticate an emulator. Keep this program out of
physical archives and reject its `QEMU ONLY` warning in the packer.

This example checks the wiring and starts the same shutdown keeper and
read-only server, with a fixed 100 MHz input and 3.3 V. It never grants
the mailbox, inherits no EMC1 pipe and makes no firmware claim. It uses
the same publication and end conditions except for owner checks. A failed
physical query or comparison cannot fall back to this entry. The installed
Warden, login fixture and both physical entries reject the read marker.

Self-review found two ways a first program could wait indefinitely. A
failed stdout close now fails the run. A completed idle poll or timed
sleep with a stalled clock also fails, even after publication. Adjacent
data events may share a tick. This does not rescue a blocked syscall.
The reader needs its own timeout and must discard data on any failure.

### Package the read profiles

Use a trusted checkout and a private directory on a local filesystem.
Under a build lease, run these commands from the root with new filenames.
The regular sparse file is disposable. Nothing here flashes a device.

```sh
python3 -B tools/test-board-query-ramfs.py
python3 -B tools/test-board-read-ramfs.py
python3 -B tools/board-read-card.py card.img written --mib 4096
python3 -B tools/board-read-ramfs.py --qemu written read-qemu.cpio
python3 -B tools/board-read-ramfs.py --qemu --check written read-qemu.cpio
```

Keep the full cardfs report with the reader verdict. RIGHT means the
tested bytes matched under the required supervision. A separate question
is how the slot handled requests. Require the revised round 57C report
before drawing that conclusion. Save the reported clock ceiling and
line count. A clean final line looks like this (the numbers can vary).

```text
cardfs: no request had to be repeated, at 50000 kHz at most over 4 line(s)
```

A line starting `cardfs: NOT CLEAN, at` can report three conditions
together. Keep the line even on VOID.

* Fallback to one data line at 25 MHz includes its cause.
* `N request(s) failed for good` counts each attempted request that
  ended in error once, even if the client shut down normally after
  EIO. Save the last cause. Requests refused before the transfer, such
  as an out-of-range request or one after known card loss, do not count.
* The recovery count and last cause cover successful retries, recovered
  CMD8 loss, driver-issued stops (CMD12) and command CRC errors after
  reads. Several symptoms can count as one recovery.

Earlier builds could report a clean slot after fallback or recovery,
and 57B could still do so after a permanent failure. The reader no
longer echoes the verdicts. Every read packer checks for the clean,
NOT CLEAN and permanent failure messages in cardfs itself. These
markers cannot prove the report ran or qualify the bus for writes.
A missing or incomplete report leaves slot health unknown.

Keep `written` with that card. Only the line containing its salt and
sector counts enters the archive as `/board-read.card` with mode 0444.
Link the dedicated `board-read` as `/bin/joey`, the chosen example as
`/bin/warden` and include `/bin/power-key` and `/bin/cardfs`. The
`--qemu` profile omits `/bin/board-owner`. Use the explicit emulated slot
and monitor check above with this disposable image. The read marker
replaces the login fixture marker and both disk words. A good run
requires the reader's final positive verdict after closing the entire
session. Treat a missing verdict as inconclusive. Check the image before
and after the guest. Compare all bytes including the sparse regions, or
hash the file length and every data extent with its offset and length.

Use the 4096 MiB default above. The previous 256 MiB example failed
before the first comparison. In this rehearsal QEMU 10.0.11 supplied a
standard-capacity card, which the driver deliberately refuses. A small
image can pass every archive check while still being unusable as a card.
Recreate the fixture and its matching descriptor together. The 4096 MiB
image exercises only the addresses it covers. Even a successful comparison
on a larger card would leave the higher addresses untested. Rebuild the
read archives from the reviewed sources with the revised cardfs report.

For offline packaging review only, `--cm4` instead of `--qemu` selects
the physical entry and adds `/bin/board-owner`. Always give it a
different output path. Never put the emulator binary on the unit.
The packer checks each role and rejects QEMU warnings anywhere in a
physical executable. `--check` compares the complete archive to a
fresh build, including the comparison line. It does not inspect the
disk. None of the profiles modifies a boot partition or qualifies the
electrical conditions for a physical run.

Review of Leda's `acfdba4d2` found a clock rollback hidden by taking
the maximum, a deadline gap on the last read and child exit, and
missing time accounting for attach and size probes. `82cf48e03`
keeps one clock history and checks the return from each operation.
The deadlines are 60 seconds to start, 600 for the session, 60 to end.
A call that never returns can still leave the machine without a verdict.

### Rehearse the owner protocol in QEMU only

`--qemu-owner` is a separate build. It requires the `qemu-owner`
example in the board-owner package and `qemu-owner-read` in the
Warden package. If either example is missing, stop there. Never
substitute a physical owner or change the chosen marker to force a run.

```sh
python3 -B tools/board-read-ramfs.py --qemu-owner written owner-test.cpio
python3 -B tools/board-read-ramfs.py --qemu-owner --check written owner-test.cpio
```

Start from the same emulated CM4 slot and disposable 4 GiB image.
Omit the login disk words, `thylacine,qemu-card` and `thylacine,qemu-read`.
For a positive control put the following properties in `/chosen`.

```dts
thylacine,qemu-owner;
thylacine,owner-scenario = "good";
```

The example owner reads the scenario itself. Give it only the standard
streams, the private record writer and the descriptor for an empty
grant. Both examples must announce `QEMU ONLY`. Keep the actual EMC1
profile, translated slot check, queries and server lifetime. This
exercises the pipe protocol without a mailbox or a DMA allocation for
the owner. The controller still belongs exclusively to cardfs.

Use one fresh guest per scenario. The agreed negative cases are
`high-after=N`, `refused-after=N`, `silent-after=N`, `slow-after=N` and
`stuck-after=N`. For `slow-after`, the owner sees 1.8 V and delays its
explanation by 500 ms. Require the reader's failure before that
explanation. Otherwise the transcript cannot distinguish withdrawal
before the message from withdrawal on process exit.
N counts successful observations, decimal 0 to 3600. Each challenge
(`?`) also consumes an observation. The owner makes two of them before
it publishes its record, so N=0 and N=1 never start cardfs. N=2
injects the first fault on the first observation after the record.
Check the trace for whether cardfs started and whether the card was
published. Pick a value that the test reaches before the final
exchange. The first fault
must void the comparison. If a server was started it must stop. In
the stuck case insist on a live challenge while the server is still
active. A timeout imposed by the host or a run that ended before
reaching the fault proves nothing. A host test alone cannot show what
crossed fd 3 in a guest.

For a second positive control use `late-after=2`. The first two
observations are good and prompt. In the example owner from
`0b0fb85fc` onwards, the first delayed answer is due after 2.2 s.
For each subsequent answer the requested delay is the last measured
duration plus 8 ms, capped at 2.9 s. Scheduling can make the observed
time longer. Earlier runs used a fixed 2.5 s delay. Require RIGHT
through the fresh post-exit check.

For the Warden death case use `good` and add the empty property
`thylacine,warden-dies;` under `/chosen`. Every other entry refuses this
marker. The owner rehearsal rejects payloads and mixed failures before
launch. At the first check at least three seconds after closing the publication
pipe with a live server, Warden exits its whole process with status 1.
No child cleanup runs in userspace. If cardfs finishes first, the run
is void and missed the fault. Require partition 2 complete, partition 3
started but incomplete and a VOID verdict. A read already in flight
can fail with EIO (`-5`). The reader can also notice Warden's death
when it checks after a read. Neither result alone shows that the
watch fired. Require silence from cardfs after Warden dies, including
no final report.

PID 1 must see both cardfs and the slot owner during service, then
neither after Warden's death **while the reader still holds its
session open**. Closing that session can itself end cardfs. Require
evidence of when the count happened even if the reader prints it
after VOID. Missing, unknown, still-running or post-close-only results
fail this check. A process listing excludes zombies and cannot
certify reap.

As a negative control repeat with an old cardfs that ignores stdin.
Require the check to fail with
`THE CARD'S SERVER OR THE SLOT'S OWNER RAN ON WITHOUT A WARDEN.`
before accepting the positive run. Keep the shutdown keeper available.
This controlled exit exercises kernel close at process death. Repeat
with an external kill before relying on that path for writes.

### Losing the monotonic clock

The board owner's mailbox and request loop use one checked clock. The
card controller uses its own. Both require two increasing, nonzero
samples before the first mapping. Only these drivers opt in. A single
check at driver entry missed both the mailbox spin and the controller
pause if time failed later.

The device clock uses `ordered_monotonic_ns` from the first startup
read through the last spin. The userspace fast path emits ISB and
`MRS Xt, CNTVCT_EL0` together. The board builds also enable
`libthyla-rs/ordered-counter` for other readers such as sleep. Ordinary
builds keep the lighter path outside the device clock. The fallback
syscall and the rules for MMIO and DMA are unchanged.

Each packer checks every linked cardfs and board-owner, including the
emulated owner. In allocated executable sections it requires at least
one counter read in the file and an ISB immediately before each read
in the same section. Read-only data shares the executable segment and
does not count. This catches accidental instruction changes. It cannot
establish control flow or clock progress on the unit.

A regular sample may equal the previous one at most 2^20 times in a
row. That is a bound on iterations, never an estimate of elapsed time.
A completed nonzero idle wait must show progress at once. Reject zero,
rollback and the final hour of the counter, which leaves headroom for
every board deadline. An initial failure returns a probe error. After
acquisition the register interfaces have no way to return a time error.
Exit the whole process with EXIT_SERVE (73), including during controller
setup. Do not wait to print, drain the speaker, reissue a command or
recycle the DMA buffer. This closes the owner's pipes or the card
connection and voids the comparison. A syscall that never returns
still needs an outside timeout.

Self-review traced the single-thread clock history across mailbox,
poll and sleep, the absence of a shared speaker reference, and the
whole-process exit. No grant, wire format or supervisor policy changes.

### First read guest, 29 December

Leda reported three starts on the Linux Pi in QEMU 10.0.11, raspi4b
(Yap 1308). The emulator kernel came from `3e7e6812f`. The first
failure was the 256 MiB card above. The second returned 13 (EACCES)
on an attempted write open of partition 2. Mode 0400 let the kernel
deny it before cardfs could return 30 (EROFS).

With `2377f7151`, both disks advertise mode 0600 for the system
principal. Self-review traced the refusal through the server. Tlopen
checks writability before granting a fid its access mode. Twrite
requires an open fid with write access. In this profile the controller
also refuses writes after `only_read`. The system partition stays
read-only even in the ordinary profile. Keep the exact EROFS check.

The Mac build with Rust 1.97.1 reproduced a 781264-byte QEMU archive,
SHA-256 `d3c9b7a9dfaf18d70398c10e6bb8be12ad408c37c74fc31d576f80d52c9ea8e8`.
At 5.6 seconds the reader reported success after 234 locations and
2242876 bytes across both partitions. The sparse image digest was
unchanged. A different salt failed at partition 2 byte 0 and a flipped
bit failed at byte 100. This tests the synthetic rate and voltage.
It does not exercise the physical slot, owner handshake or firmware.

An EOF used to produce the same message as malformed bytes. Warden
now names the pipe and the reply still outstanding. A closed pipe need
not mean an exited process. The failure and cleanup paths stay the same.

### Review 57A, first diagnostic

In the Warden host transcript a withdrawn owner may exit with an error
200 ms after the server stops. A silent process with the same hangup
is stopped at one second. Both runs fail. A clock stall and an EOF
before readiness are separate cases. The expired-reply assertion first
counted the new zero-time hangup check as another wait. It now checks
the poll count and elapsed time. The failed run and its correction are
host evidence only. The provider tests remove and corrupt each additional
clock, supply and bus property before any launch. They also check the
hex limit with a 4096-byte property containing escape characters.

### Review 57A, live checks

`python3 -B tools/test-board-guards.py --mutants` runs the pure clock and
EMC1 suites and recompiles each injected fault in isolation. A fault
must fail its named test. In particular, change the status of each GPIO
answer independently. The operator's 99,997,560 Hz measurement is still
insufficient for a grant. Its selector read high, and even a low level
does not prove a reset or maintained bounds.

In the Warden transcript a 4.5 second session needs four questions,
including both endpoint checks. Another session ends between the two
parts of an answer. Silence on the second question stops the server
after a further eight seconds under vote 46. Loss of the shutdown
keeper during the watch must stop it within the next polling step. The tests exercise
software decisions and cannot demonstrate ordering on real hardware.

### Combined owner and reader in QEMU, 29 December

The Mac and Linux tables in this section and the next are historical.
These builds predate the linked counter check and the revised cardfs
report. Their final line covered repeated transfers only.

Leda ran ten guests at `3476b4ca3` on the Linux Pi with QEMU 10.0.11
and the kernel from `3e7e6812f` (Yap 1322). Each used the same 4096 MiB
card with salt `0123456789abcdef`. The before and after card digests
matched on every run. Only the two positive controls returned RIGHT.
Each read 2,242,876 bytes and reported no repeated requests.
At that revision one observation stood behind the record: what is N=1
in the table is N=2 since the owner asks twice (05cbed4cb).

| Guest | Observed result |
| --- | --- |
| `--qemu` | RIGHT with the synthetic clock and no owner. |
| `--qemu-owner`, `good` | RIGHT through the record pipe and owner protocol. The clock bounds limited the card to 35 MHz. |
| `high-after=0` | No record. Warden never started cardfs. |
| `high-after=1` | Cardfs started. Owner stdout closed before SAME and Warden withheld the card. |
| `stuck-after=1` | Cardfs started. The five-second challenge deadline expired before publication. |
| `high-after=3` | The server stopped during comparison. The next read returned EIO and the result was VOID. |
| `refused-after=3` | The server stopped during comparison. The next read returned EIO and the result was VOID. |
| `silent-after=3` | The server stopped during comparison. The next read returned EIO and the result was VOID. |
| `stuck-after=3` | Every byte matched. Warden exited with status 1 without a fresh SAME, so the reader returned VOID. |
| Reader paired by hand with the `qemu-card` Warden | The pool opened for writing. The reader returned VOID before reading any bytes. |

In the three EIO cases the read failed while Warden was stopping the
server. The reader never observed Warden's death in its separate check
after each read. The host test
`a_warden_that_ends_while_the_card_is_read_ends_the_reading` covers
that branch. The late stall proves that matching bytes alone cannot
earn a positive verdict. The reported result does not locate the
timeout in a periodic or final challenge. The host test
`challenge_during_service_and_again_after_exit` distinguishes those
paths. The digest compares final contents. It cannot rule out a write
followed by restoration of the original bytes. The physical mailbox
and slot remain untested.

Leda built both guest archives on the Mac at `3476b4ca3` with rustc
1.97.1 (`8bab26f4f`) and Cargo 1.97.1. Both matched fresh builds.
Astra checked the two archive hashes and the corresponding build and
`--check` logs against Leda's report (Yap 1325).

| Guest archive | Bytes | SHA-256 |
| --- | ---: | --- |
| `--qemu` | 787432 | `8b55d267cd83268480940c1549cbdc52008885355f5c7c34a361e2bcd13989b8` |
| `--qemu-owner` | 955000 | `9a21e9e874deca3d8e4cc3b39a9566749c5f2417681ecaae96463e4fd38ef580` |

### Offline builds of the combined revision, 29 December

Astra built `65a005482` on ARM64 Linux with rustc 1.98.1
(`48a229cea`) and Cargo 1.98.1 (`797e8a9bc`), targeting
`aarch64-unknown-none`. The two commits used here have identical
`usr` and `tools` trees. Only the dossiers changed after `3476b4ca3`.
All four Linux archives matched fresh `--check` builds. These hashes
identify offline builds. The guest runs above used the Mac builds.

| Linux RAM archive | Bytes | SHA-256 |
| --- | ---: | --- |
| Firmware query | 530964 | `fc0fb288dbcf960a18bc5adde15a2ea11add436ba10598619149b9ea8430aa2f` |
| `--cm4` read | 966744 | `a718100a00a3c9cfda2671765d2323158f38448cc386175ec3a926a1aa6fa007` |
| `--qemu` | 795472 | `44c313c770d972edf8786c07110ed282785f67cd17d4ebf597e58a8dff17f6aa` |
| `--qemu-owner` | 963184 | `9e75b1ca19c139ea1c6f2d01df66afad62090cc5b6566276b358ded44cc5061b` |

For each QEMU profile, re-encoding every newc member reproduced the
original archive on each side. The two builds agreed on names, order,
modes and the 41-byte `board-read.card` (196605 and 8058880 sectors).
Only executable bodies differed. Their embedded compiler versions
agreed with the two build reports. The host and compiler changed together,
so these checks cannot isolate the cause to the compiler alone. Preserve
the source revision, `rustc -Vv`, `cargo -V`, descriptor and packer output
together when comparing a future build.

The Linux query and CM4 read archives shared the physical owner. Only
the latter included cardfs. The three read archives shared identical
reader, cardfs, keeper and descriptor bytes. All four Wardens differed.
The CM4 read build uses the 4096 MiB descriptor for packaging tests.
Do not infer the physical card geometry or electrical state from it.

On this revision the Linux Pi passed 8 query and 9 read packaging tests,
18 reader tests, 15 owner and firmware tests, 43 Warden tests and 66
controller and cardfs tests. This included both host cases named above.

### Review 57B, Linux builds on 29 December

These hashes predate 57C. Keep them for comparison only.

At `5a1bd7507` Astra checked Leda's `1d089de21` and the Warden and
packer changes together on ARM64 Linux. Rust 1.98.1 (`48a229cea`)
and Cargo 1.98.1 (`797e8a9bc`) targeted `aarch64-unknown-none`.
The query and CM4 read each matched a second, fresh build. The QEMU
archives below were linked once each. All three readers used the same
41-byte descriptor as the previous Linux run.

| RAM archive | Bytes | SHA-256 |
| --- | ---: | --- |
| Firmware query | 531460 | `6024c9f6816528859a5d7d74a2c51b2e6e39c600f2328a022b16cca9a946f42e` |
| `--cm4` read | 963104 | `c8f899d9695062589af52d3ae5e08e21d47b5f09cfeae37fec2ac6c32685819d` |
| `--qemu` | 796520 | `dff932ce3e145e14e8659086ba06d9180687548ecd23360b94fa67525518724a` |
| `--qemu-owner` | 964616 | `7b93d72cd82d4e726b91955fe8a2bc0bfb5f72897b01f658598c0ac814454b54` |

Deleting the ISB in a scratch build gave a linked board-owner that
the query packer refused at file offset `0x5e30`. No archive appeared.
The original files matched their hashes after restoration. The six
driver copies in the old Linux archives above also failed the new
adjacency check. The old barrier was in the caller, farther from the
shared counter read. This checks instruction placement only.

A separate pass through the executable load segments of the new files
found two counter reads in each driver copy, all twelve immediately
preceded by ISB. The ordinary Warden, owner and cardfs also linked
without the private Cargo feature.

The host passed 11 query and 10 read packaging tests, 45 Warden
tests and 14 clock and controller-record tests. Each of 64 Warden and
19 guard faults compiled and failed its named test. In particular,
truncating the SoC ranges after two rows hid the invalid third row.
In that test the query still refused to launch. The missing bytes
in its refusal were the regression.

Self-review checked the 256-byte slot window and physical base, the
bounded hex output from the original property values, distinct archive
roles and rejection before publication. No grant or disk mode changed.

### Review 57B in the emulated Pi 4

Leda verified the inputs and started the query and both QEMU archives
in QEMU 10.0.11 (`raspi4b`, kernel from `3e7e6812f`, SHA-256 prefix
`e3415000150f1047`). The kernel sources were unchanged at `5a1bd7507`.
Astra checked the two run summaries against Leda's report (Yap 1352).
The physical read archive was only built and compared offline.

The query used the exact 531460-byte archive above with no card.
It completed 60 observations. The longest wait reported was 61 µs.
The firmware answered the clock state tag but gave no values for the
measured rate or selector. The zero rate in the summary represents a
missing measurement. The owner declined to vouch for a card. The kernel
retained one 4 KiB DMA page on owner exit. Warden exited zero
and PID 1 reported no disk, login or retry. This tests the query path
through the physical owner's code. It gives no evidence about the
response times or measured clock on the uConsole.

The nine card starts used the 4096 MiB fixture with salt
`0123456789abcdef`. Only the two positive controls returned RIGHT,
with four data lines and no recovery. The guest never produced
`NOT CLEAN`. Host tests exercise that report.

| Read scenario | Starts | Observed result |
| --- | ---: | --- |
| `--qemu` | 1 | RIGHT, 50 MHz ceiling. |
| `--qemu-owner`, `good` | 1 | RIGHT, 2,242,876 bytes compared, 35 MHz ceiling. |
| `high-after=3` | 2 | VOID, EIO at byte 2033152 of partition 2. |
| `slow-after=3` | 2 | Same EIO. VOID at 3.1 s preceded the owner's explanation at 3.6 s. |
| `silent-after=3` | 1 | VOID, EIO at byte 1312256 of partition 3. |
| `stuck-after=3` | 1 | All bytes right, clean server report, confirmation lost. Warden exited 1 and the result was VOID. |
| `qemu-card` Warden substituted | 1 | Opening partition 3 for writing succeeded. VOID before reading data. |

The substitution is a negative control for the emulator only. Replacing
just `bin/warden` in the QEMU read archive reproduced the 843944-byte
test image, SHA-256
`8990cb0857811cab1ab0b080cab4121359062be88c2cc20309b308678ddd1ac8`.

The first `slow-after=3` harness failed. It waited for the explanation,
then searched forward for VOID which had already arrived. It timed out
after 90 s. Replaying that order reproduced the failure. Leda changed
the order in the harness, reran that case and `high-after=3` with the
same images and saw both pass. The final harness checks byte offsets
in the complete transcript. The first explanation must follow the
failed read, regardless of where VOID falls or how the socket splits
the lines. Both delayed transcripts passed that check. The immediate
high-selector control had the opposite order.

The original sparse-file check treated any failed search for the next
extent as end of data. The corrected check accepts only ENXIO for that
case and rejects an incomplete extent read. Scratch tests caught an
I/O error and a short read. Leda reproduced the before and after digest
prefix `ea5676638d9303af` with the stricter check on the same fixture
and detected both a changed bit in the last extent and zeros written
into a hole. The nine runs reported matching digests under the earlier
check. Neither check can exclude an intervening write followed by
restoration. No physical card was exercised.

### Review 57C, Linux builds on 29 December

`af364d3cb` includes Leda's `a721b87b5`. These first builds exposed
a console race during simulated card removal. For further rehearsal
use the builds at `f1ed34b38` below.

Each archive matched a second fresh link on ARM64 Linux with the
57B toolchain. The descriptor, including the 4096 MiB fixture sizes,
is unchanged. Only the query and two QEMU archives went to rehearsal.

| RAM archive | Bytes | SHA-256 |
| --- | ---: | --- |
| Firmware query | 531356 | `343623313d25bb7e2f5d59ac69adf47141400838900c1855ccba314eb1a14add` |
| `--cm4` read | 968104 | `1a3860d5ad0c755e517911f105c0788e92347c565b0e06448ee4f99980a860bd` |
| `--qemu` | 801152 | `5df1735f64215b3acc00c3bc1097db02651b9024fd73cfcb16e6691d0bc683c1` |
| `--qemu-owner` | 964784 | `ca1e4124dc357926d9d3404ca0b61cbfef3ed02de2a0ef11f0cadc2742cd9334` |

All four new Warden tests failed on the preceding code. The revised
code passed 49 tests and caught all 71 individually planted faults
in their named tests. In one fixture 260 skipped nodes preceded a
working slot. Success stayed quiet. Removing its `compatible`
gave 256 explanations and five omissions. Self-review checked that
the cap only limits output, duplicate IDs retain both property names
when present and the tested refusals happen before any driver
launch or publication.

The host passed 72 controller and cardfs tests, 18 reader tests and
21 packaging tests. The revised packer rejected the cardfs from
all three 57B read archives and repacked all three new archives
byte for byte. The reader no longer carried either cardfs verdict.
The query omitted cardfs. All twelve linked counter reads across the
six driver copies immediately followed ISB. The ordinary Warden,
board-owner and cardfs also linked.

Leda ran QEMU 10.0.11 on `raspi4b` with the rehearsal kernel built
from `ed36831a6` (SHA-256 prefix `d3fbaec4fa680119`). Astra checked
the kernel digest, run summaries and serial logs. Six of the first
nine starts passed. The two property refusals showed the expected
bytes, then the harness accessed `.d` on a bytes value. Both passed
when repeated with `.decode()`.

Ejecting the emulated card after partition 2 caused the harness to
time out after 90 seconds. The raw serial log preserved the cause.

```text
board-read: partition 3, byte 0: 4096 bytes asked for, answer cardfs: the card is gone
-5.
```

The server reported one permanent failure and `NOT CLEAN`. The reader
returned VOID, but the complete error line never appeared. A formatter
made one system call per fragment. Leda changed both first programs
to prepare each line and submit it in one call in `f1ed34b38`. This
removes the gap between fragments. It cannot guarantee delivery
through a stalled console.

### Review 57C after the console fix

At `f1ed34b38` on the same host, all four private archives matched a
second link. Only `bin/joey` changed in each archive. The driver
copies and all twelve counter sites were identical. The fifth archive
is a negative control for QEMU only. Starting with the new `--qemu`
archive, Leda's swap tool replaced only `bin/warden` with that
revision's `qemu-card` example. Never use that archive on hardware.

| RAM archive | Bytes | SHA-256 |
| --- | ---: | --- |
| Firmware query | 529716 | `a7abe306d969880fed93644349e5a14c1adb86726ddc818edc542a265995bd4b` |
| `--cm4` read | 970472 | `6f501e86911982f7b3d38ebc95fbd11df974bc5b028863e847af8e7b769ce2ae` |
| `--qemu` | 803520 | `4623c2d3cabe5dc672793b5a91944efe1ceb6d0ddc98efcdd3e70ca9c9be390d` |
| `--qemu-owner` | 967152 | `ddaecac6c3dcc3f7e1a66ea7d45bd3844f954e7de7e6675320c78b79443709eb` |
| QEMU writable control | 851168 | `1d368310f06e1dd3e890af79e51f2227eea72499507f502f2c2c6e3c9e0b0036` |

The ARM64 host passed 7 board-first tests, 18 reader tests, 21
packaging tests and 13 console checker controls. The source check
flagged both previous formatters when restored in a scratch copy.
The corrected tree had no such match. This check recognizes the
direct `write_str` pattern. It does not cover every way to split
a line or resolve all variable test strings.

Leda repeated all nine scenarios and added the writable control on
the same emulated Pi and kernel. Astra checked the ten serial logs
and the harness results. Only the two positive controls returned
RIGHT. The eight starts with a card all reported matching before
and after digests (prefix `ea5676638d9303af`).

| Scenario | Result in the final run |
| --- | --- |
| `good` and `read` | Each compared 2,242,876 bytes. No repeats, four lines, 35 and 50 MHz ceilings respectively. |
| `high-after=3` | EIO at byte 2033152 of partition 2, then VOID. No final server report. |
| `slow-after=3` | EIO at byte 1967616 of partition 2. VOID preceded the owner's explanation. No final server report. |
| `stuck-after=3` | Clean server report, Warden exited 1, VOID. |
| `pulled` | The 4096-byte read at the start of partition 3 printed its complete `answer -5.` line. NOT CLEAN, one permanent failure, card gone, VOID. |
| `mmc-off` | All nine bytes of the controller's disabled status appeared before the no-host error. No card server. VOID. |
| `writes` | Partition 3 opened for writing. The reader refused it before comparing data. VOID. |
| `query-phandle` | Both mailbox properties appeared with values `00000031` and `7ffffff1`. No owner launched. |
| `query` | 60 answers in 59 seconds. Longest wait 87 µs. No usable clock measurement. Warden exited zero. |

The withdrawal offsets depend on progress at the time of the
challenge. Loss of the owner can stop the server before it reports,
so a missing line leaves recovery history unknown. The `--cm4` read
archive was only built and checked offline. The runs give no evidence
about card reset, firmware timing or signalling on the uConsole.

### Review 58, Warden lifetime and confirmation tests, 29 December

The first pair uses Leda's `2d7476b3c` with the Warden changes in
this checkpoint. These are rehearsal inputs. Keep the 57C results
separate. No physical slot, display or battery test is implied.

* On ARM64 Linux with Rust 1.98.1, the Warden suite passed 53 tests.
  Restoring just the five-second constant turned four red, including
  the split answer at the final check. The new transcript accepts
  7,999,999,999 ns and rejects 8,000,000,000 ns. A hangup after
  `SA` stops the server at 3.2 seconds into the exchange.
* The first pass failed the keyless keeper test. It expected a live
  writer on the last empty wait after already reaping the server. The
  corrected test requires it open through keeper restarts and closed
  at that wait. Production code did not change.
* The first 81 injected faults failed their named tests. Review 58 F5
  added a check at the diagnostic call itself. Reran the 53 tests and
  five targeted faults, including a new one holding the writer past
  that call. All five were caught, 82 distinct faults in total.
* Also passed the first program (7), reader (19), SD and cardfs (74),
  owner (21), mailbox (9), clock (5), EMC1 (9), shutdown (52) and
  packaging (11 query, 10 read) suites. The four standard archives
  rebuilt byte for byte. The write control substitutes only the
  `qemu-card` Warden. The read profiles share the 41-byte descriptor
  for the 4096 MiB fixture, salt `0123456789abcdef`.

| Rehearsal input | Bytes | SHA-256 |
|---|---:|---|
| Query only | 529940 | `7cfd9ee57c78f6e68c720336009d6063cd995dc5401eda69fb751f69bc0499e6` |
| CM4 read, offline only | 978672 | `2e67024431714a760548e2d1eb599b85ddc2272edb7e8fea2ba3bd25fe736b59` |
| QEMU read | 811568 | `cb35edfc178ab1c710ecec403b83caed61945084a8f67c1c15a648deef998a2f` |
| QEMU owner and reader | 975008 | `cbb502676ab7643169591b3623ae57c72a9150ab30bbaa03c6f598a740d3523c` |
| QEMU write control | 859264 | `2450c960aced3707225396f2248626bfe88c0250415563607d15412fc1b674b9` |

These first archives have two known limitations. The owner can block
logging a slow answer and miss confirmation (F1). The reader closes
its session before checking for survivors (F2). Both are reasons to
retain these archives as controls only.

### Review 58, guest checks and their limits, 29 December

Leda ran QEMU 10.0.11 with kernel `d3fbaec4fa680119`. On the first
pair (`ff7c3ffaa`) 11 of 14 script checks passed. The script missed
EIO from the in-flight read, expected a resident Warden to leave in
the write control and expected a newer reader in the old-Warden
fixture. In the negative control the old server (`f1ed34b38`)
printed its final line and the reader still reported no survivors.
The last line exposed the false pass.

Leda moved the owner's slow message to a separate thread and the
reader's first survivor check ahead of close (`8ea51cf86`). The
combined revision `101e9af86` failed in the guest. The cardfs watch
tried to commit a stack that was already backed. The kernel refused.
Revision `4eb60e01e` removed the redundant commit.

Leda substituted the reader, both owners and cardfs built directly
with Cargo at `4eb60e01e`. All 15 revised script checks passed on
this mixed set. The old Warden lacked a pipe and cardfs refused to start.
The late answer still gave RIGHT. The write control printed one pool
report. With Warden dead, a partition 3 read returned `-5`, cardfs
gave no final report and the reader found neither process. With the
old server the reader now detected a survivor. That server continued
for six seconds after Warden died, until the reader closed.

**Binary comparison.** None of the five supplied member digests matched
the fresh `4eb60e01e` builds. The four substitutions lacked the packer's
`libthyla-rs/ordered-counter` and path remapping. The device clock
orders its own reads, but these programs could use unordered reads
elsewhere. The simulated owner was 16 bytes larger. Power-key came
from the older archive. Its only changes in the fresh ELF sections
were three bytes of source line numbers in `.rodata`, consistent with
the one-line shift in `libthyla-rs` (4519 to 4520 and twice 4658 to
4659). Keep the 15 results as observations of that combination only.

On ARM64 Linux with Rust 1.98.1 the clean `4eb60e01e` build passed
271 host tests, including 20 reader and 53 Warden tests. All four
packer outputs matched a second build byte for byte. All 23 timer
reads across their 17 executable members had ISB immediately before
them. The separate QEMU write control replaces only the Warden in
the QEMU read archive. Its `qemu-card` example uses the ordinary build
without the feature and has one unordered read. It never owns the
physical slot. Keep this exception specific to that control.

**When were survivors counted?** On EIO both immediate waits can still see
Warden running. The reader then closes its session and takes the
count later. The same sentence reports either ordering. The run
demonstrates a failed read and silence, but leaves the time of that
count unproven. Leda changed the reader in `4cea10a7a`, included
in `3a17dd27f`. After a failed read it allows up to five seconds
for Warden to end, then as much again for the other two. If Warden
ends in time it records the result before closing. A Warden already
gone at the final check before close also voids an otherwise successful
read. For both death cases require the expected process result
followed by `That was seen before the session was closed.`

### Review 58B, checked rehearsal inputs

Built from `3a17dd27f` on ARM64 Linux with the same toolchain. The
20 reader and 21 owner tests passed. Each standard archive matched
a fresh build. Only the reader and the two owner binaries changed
from the packed `4eb60e01e` set. The same 23 timer reads were ordered.
The separate write control uses exactly the ordinary example below.
The startup change is absent from all five.

| Rehearsal input | Bytes | SHA-256 |
|---|---:|---|
| Query only | 537100 | `c8a8be510970008606cc5442a0371f69e5e566ebf69670da283d2b3f1c2c1f7d` |
| CM4 read, offline only | 986048 | `a1b2252c9ff366a9ba617200cc889720f5bf961fd887bb9bb6a41a48e122386f` |
| QEMU read | 811784 | `d95e01b447a2b27266e2ec7993e7d4a74b52f3362885897a21a67aa74b269c6c` |
| QEMU owner and reader | 982480 | `8f23e3ba4107e2c6f549741763a92215b9c0c12e3da052392868cda07a00dab1` |
| QEMU write control | 859480 | `6412bde688234554267b473c35bebcd8f1edd978bd6476c7a0a0db6e36b4da39` |

The QEMU write control uses `bin/warden` from
`cargo build --release --locked --offline -p warden --example qemu-card`
in `usr/`. Its SHA-256 is `1a553702aff15d4654e0b3aad0b6b73fa7c20b4bb133ec25bd837188e8fa0e17`.
Only that member has the expected unordered read at file offset
`0x9054`. The control and three diagnostic archives went to Leda
with the same 41-byte descriptor as in review 58. The physical CM4
read archive stayed offline.

### Review 58B, checked guest runs on 29 December

Leda verified the four supplied archive digests above before starting
the guests. All 15 checks passed with kernel `d3fbaec4fa680119` and
QEMU 10.0.11 (`raspi4b`), from 10:36:32 to 10:40:17 UTC. Thirteen
used an emulated card. The card contents matched before and after.
Leda made two additional archives for negative controls. One used
the old server in the owner archive. The other used an old Warden
with the current reader and server.

* In `warden-dies` the in-flight read returned `-5`. The reader found
  neither server nor owner and explicitly reported that it checked
  before closing the session.
* In `unkept` the same check found the old server (`f1ed34b38`)
  still running before close. A reader that closes first can miss it.
* `silent-after=3` stopped at 6.1 seconds. `stuck-after=3` reached
  the deadline at 11.2 seconds. `late-after=2` gave RIGHT and the
  slow answer of 2501 ms was reported once.

These observations apply to the RAM rehearsals. They do not establish
recovery after a physical power cut, progress of a stalled supervisor,
or the clock and signalling voltage at a cold CM4 handoff.

### Installed image, two starts from the same emulated card

Leda's V-1B check passed both starts (10:40:44 to 11:12:00 UTC on
29 December). The installed image used cardfs, Warden and power-key
from the `3a17dd27f` write control. Both starts reached login. A line
written without an explicit sync survived the orderly shutdown and
was found after reboot. This checks orderly shutdown on the emulator.
The comparison says nothing about durability on sudden loss of power.

The same correction applies here (Yap 1452, 2366). `pi-talk2.py`
also read `/bin/*` from RAM. The two samples of 172 pages in `last3.out`
leave cardfs memory use during a sustained card read unmeasured.

The first start took 1149 seconds. It provisioned accounts on a fresh
pool, including a new user in each of 20 login cycles. Leda measured
10 to 13 seconds per creation. The next boot could reuse those users.
Comparing that first start to a 737-second run on an existing pool
confounds provisioning and login. The first Go build was also slower
by about 30 to 40 seconds. An empty cache is a possible cause that
has not been tested.

### Separate Warden startup change on `3a17dd27f`

The strengthened tests check the server's writer at the call that
would print a diagnostic. They also check the readiness pipe, the
shutdown keeper's identity and the kill and wait counts. Against
the previous Warden, ten of the 53 tests failed. Seven reached the
success message before joey's pipe had been written. Two reached the
early exit message with a writer still held. An uncertain wait on
the keeper led to a kill by PID.

With the change, all 53 tests passed on ARM64 Linux. Each of 88
planted faults compiled and failed its named test. The six new
faults cover logging before timeout cleanup, keeper loss or
publication rollback, and signalling an uncertain PID. The joey
handshake test passed and caught 14 planted faults. The ordinary
Warden and its examples linked for bare ARM64. The toolchain still
warned about the existing `outline-atomics` setting.

Self-review covered child ownership, loss of a PID, failed kills,
reuse of a button driver, failure to publish and release of the
only writer. Leda reviewed the startup diff and flagged the remaining
risk of blocking console output during supervision. No guest result
above includes the startup change. Before allowing writes on a real
slot, keep the supervision thread out of the console, test loss and
recovery with a live pool and resolve the warning display described
in [BOARD-CARD-LOSS.md](BOARD-CARD-LOSS.md).

### Review 59, ordinary Warden on the emulated card

The follow-up to `181186dfb` leaves executable code alone. It records
the shutdown keeper exception on a failed card start (F1) and the
console wait between publication and the first supervision pass (F2).
That wait is acceptable here only because the ordinary entry has no
physical slot owner.

For F3 the host double counts nonblocking child checks separately
from blocking waits and the keeper liveness checks. The old double
missed an extra check after loss of tracking and a retry after a
failed check at READY. With the new double both faults failed their
intended tests. A third fault reported success before writing the
readiness line to joey. The keyless keeper test caught it at the
diagnostic call.

All 53 normal tests passed on ARM64 Linux. All 16 faults targeting
the six affected startup tests were caught, including those three.
The previous 88 and three additions give 91 distinct faults across
the two runs. Only the focused set was rerun for review 59.

The `qemu-card` Warden built from `181186dfb` matched the rebuild
with the review comments byte for byte. It replaced only
`bin/warden` in the checked `3a17dd27f` QEMU write control. The new
ordinary Warden's one unordered read is at file offset `0x9044`.
This image belongs only in the emulator.

| Input | Bytes | SHA-256 |
|---|---:|---|
| Startup Warden | 309560 | `54c4c1cba1f513a26a6226d56adf418faa5d6e275d5c5c170128a3783229f5bd` |
| QEMU write control with that Warden | 859552 | `8499790066ce14aa611e3d65aca5a79ec94a29d441767de59080cf962a63e615` |

Leda checked both digests before the guest tests. Both passed on
29 December from 11:25:11 to 11:37:21 UTC with kernel
`d3fbaec4fa680119` in QEMU 10.0.11 (`raspi4b`).

* In the 17-second write control the reader's close ended the server.
  Warden reaped it with code zero, reported both disks closed until
  restart and stayed resident.
* The whole boot used the earlier installed image with just this
  Warden substituted. It reached the shell in 706 seconds on the
  previously used pool. Power-key came up at 169.4 seconds. The
  server's success line and joey's resident line appeared at 169.6
  seconds. Both pools were served and the boot check passed.

The server message appeared first. Scheduling can let either process
log first after the readiness write. The host test checks the actual
pipe at the logging call. Neither successful guest start exercised
the rejection paths.

### A silent server on the installed login path

Use only a private QEMU image with the tested startup Warden.
Build the negative control from `usr/` after preparing the same
vendored dependencies as for the Warden.

```sh
cargo build --release --locked --offline -p warden \
  --features libthyla-rs/ordered-counter --example qemu-silent-card
```

Use the full login ramfs from the successful boot. Keep its original
`bin/joey`. The small diagnostic archive has a reader under that name
and cannot exercise login refusal. Replace only `bin/cardfs` with
the built `examples/qemu-silent-card` executable. Check the names,
permissions and all unchanged members against the successful run.
Keep the fixture out of standard packers and off physical media.
There is no runtime switch.
The kernel still supplies the usual descriptors. This program never
claims a register, posts a service or writes the readiness pipe.

Require these events in order on the guest console.

1. `QEMU ONLY silent-card: tick 0` and consecutive ticks about 500 ms
   apart. Each tick goes directly to the kernel log. A missing line
   or early exit cannot demonstrate a live but silent child.
2. Warden's `cardfs pid=...` timeout with the full 10000 ms readiness
   budget, about ten seconds after the first tick. Reject later ticks.
3. `warden: required cardfs failed before readiness; cannot boot`.
4. `joey: /warden FAILED (bind loop: discover -> grant -> spawn)`.
   EOF before any bytes returns zero from `joey_read_ready_line`.
   Joey then reaps the failed Warden. The other failure message about
   a bad readiness line would indicate a different path.
5. The kernel reports that `bin/joey` exited nonzero. A host timeout
   or emulator stop alone cannot stand in for the guest failure.

Reject the fixture's `failed` line, card success, a resident Warden,
served pools or login. Console timing does not distinguish termination
just before a diagnostic from termination just after it. The host
tests check that order directly.

**Build checks on 29 December.** The standalone example needed
its own `ThylaAlloc` for the tick string. The first build lacked it
and failed to link. The initial local substitution tool changed the
case of two hex digits in the CPIO header. Preserving the original
header except for the length made the byte comparison pass.
Self-review checked the bounded sleep loop, separate log and
readiness descriptors, lack of register access and isolation from
all standard profiles.

| Private test input | Bytes | SHA-256 |
|---|---:|---|
| Silent server | 108200 | `82f22d27a4fcd6bfad1101319f20c6a435b2421b4a7889c90ab2e412f4aaffc0` |
| Diagnostic archive containing it | 769176 | `0eb4838555202e3f6274594dfb6dbcdd3f54bff9664c1a7f1adc3185db7c0582` |

**Installed guest.** Leda ran the negative control on 29 December
from 11:43:49 to 11:46:56 UTC with kernel `d3fbaec4fa680119` in
QEMU 10.0.11 (`raspi4b`). The login image used the silent server
above and the ordinary startup Warden (`54c4c1cba1f513a2`).

| Guest seconds | Observation |
|---:|---|
| 169.8 to 179.8 | Ticks 0 through 20, no gaps |
| 179.9 | Warden reported the 10000 ms readiness timeout |
| 180.0 | Warden refused the boot, then joey reported the bind failure |
| 180.0 | The kernel stopped with joey's nonzero exit (1) |

There was no fixture error, successful server, resident Warden,
served pool or login. The boot was refused while the server had
remained silent on its readiness pipe. Tick 21 would have fallen
at 180.3 seconds, after the machine stopped. The missing tick
cannot prove the child was killed.

### Combined Warden and card checks, 29 December

The final local pair `b331ab159` includes the startup change and
the isolated negative example. On ARM64 Linux with Rust 1.98.1 it
passed all 271 focused host and packaging tests. The four standard
packer outputs matched fresh builds. All 23 timer reads in those
archives had an ISB immediately before them. The firmware query was
identical to the `3a17dd27f` query. In each other archive only Warden
changed. The silent server is absent from all five.

| Input | Bytes | SHA-256 |
|---|---:|---|
| CM4 firmware query | 537100 | `c8a8be510970008606cc5442a0371f69e5e566ebf69670da283d2b3f1c2c1f7d` |
| CM4 comparison, offline only | 986192 | `4deb2cdfed284c03a49ebd7461d97a318271de032b8a66289fdddd2f8763d9a6` |
| QEMU comparison | 811856 | `ba6f5c696e6bddd8788c4392fd06d238baa789ddb8036b330d2e5eab65b0a125` |
| QEMU owner and reader | 982696 | `e1c7a3fa5ebac0d2f38a34732a3eafd7869e0f9f8c2f92b1156c2da17ec8a48a` |
| QEMU write control | 859552 | `c1b67167d01d77f9e594b455d7ce1bd756be918bb2e2531048ac87c26849e0ae` |

The ordinary Warden in the separate write control has SHA-256
`9e7c4d73b63a9c7a2ec3adf9a5ff65581c32442fbc459e7edf6786da6b3a9afe`.
Its single unordered counter read is at `0x9044`. Unlike the four
standard builds, this example uses an unremapped build directory.
It differed from the one in the startup guest even in the code
section. Changing the embedded path in a copy did not reproduce
the earlier file. Rebuilding with just `--remap-path-prefix` from
the new source root to the previous one reproduced the entire
`54c4c1cba1f513a2` executable and the `8499790066ce14aa` write
control byte for byte.

Leda checked the four supplied archive hashes and ordinary Warden
hash before starting the guests. All 15 checks passed in QEMU
10.0.11 (`raspi4b`) with kernel `d3fbaec4fa680119` between 11:56
and 12:00:38 UTC. Thirteen starts used an emulated card. Its bytes
matched before and after the set. Before the reader closed its
session, `warden-dies` found neither child and `unkept` found the
old server. Silence was detected at 6.2 seconds in `silent-after=3`.
The late answer in `late-after=2` was reported once at 2501 ms and
the read succeeded. The CM4 comparison image stayed offline.

### Writable owner rehearsal, 29 December 2026

Built on ARM64 Linux from `64ff793a9` plus this change with Rust
1.98.1. The ordinary Warden and all seven examples linked offline for
`aarch64-unknown-none`. The writable owner banner appeared in the
new executable and was absent from the ordinary Warden, `qemu-card`
and `qemu-owner-read`.

The host suite passed 62 tests. The new cases run the example entry,
the real grant, publication and supervisor code and the worker body.
The host supplies the children, pipes, scheduling and clock. A wait
yields to the worker without advancing the supervisor. Across 30
simulated seconds with the host double splitting each reply over a
fixed 2.5 seconds, questions started at 0, 2, 6.5, 11, 15.5, 20,
24.5 and 29 seconds. Shutdown
interrupts the last exchange. Missing and partial replies and a reply
completed exactly at the deadline all withdrew at 10 seconds from
the last proof. Idle EOF at handoff or 400 ms into the idle period
withdrew without another question. A lost targeted wait for each
startup PID stopped only the two remaining tracked processes.

Review of the guest harness found a race in the initial draft.
The owner closes stdout before it explains a failed observation.
An immediate kill after server exit could lose that explanation.
Use the bounded reader grace after server exit. Check withdrawal at
400 ms, an owner finishing at 600 ms, the full second for a stuck
owner, a frozen clock and loss of the owner PID during the grace.

Self-review covered inherited descriptors, the narrow grant,
rollback after publication failure and cancellation before logging.
The initial draft sampled the clock again at handoff. This could
extend the first renewal by the time spent starting the worker.
Use the last checked reply time throughout and test a handoff delayed
by two seconds. An unrelated child exit preserves the stop pipe.
A failed wait discards the uncertain PID without a signal.

The first mutation run exposed an ineffective test injection.
Moving the launch into a helper made a local binding drop the record
writer before the handshake, just as the real code does. The corrected
injection leaves the writer open across the return. The existing
two-pipe test rejects it before any read. The separate early-success
injection still named the server from inside the extracted publication
helper, where it no longer compiled. Move that fault to the caller
immediately before publication and require the designated test to fail.
The original stale-PID injection also tried to wait on the retired
owner. Its second assertion during cleanup aborted the test process.
Inject just the stale signal to check the named assertion in isolation.
Only a compiled fault failing its designated test counts as detection.

Across the runs all 114 distinct faults failed their designated test.
The final two groups ran 34 each, including every new fault, the
repaired injections and both earlier report checks. The remaining
46 results came from the runs before the post-exit grace change.
The final clean suite passed in both groups. The final source and
test files matched the host checkout byte for byte. The release
build gave SHA-256
`aa9c537b4e5e1ab5068525cb0053c4c8ecf2543d3d9bbfc82917ec2301ff6d9b`
for this build of `qemu-owner-card`. This identifies the executable
tested for the banner, without claiming a reproducible build path.

These checks do not exercise native thread scheduling, a trusted
panel, a loss notice on screen or a recovering filesystem. Section 12
requires separate guest evidence during writes and on the next boot.
Physical writable startup remains disabled.

### Audit 61 follow-up, 29 December 2026

Leda's review of `62a2d6490` identified the following work for Warden.
These items concern the private QEMU example and shared CM4 checks.
Physical writable admission remains closed.

* F1. Adjacent reads of the raw virtual counter can appear reversed
  under speculative execution. A healthy system could withdraw both
  disks. There is no observed A72 failure. Require the ordered clock
  API at every CM4 timestamp, independent of feature selection.
* F2. Preserve a worker failure reason through termination. First close
  the server stop writer. Only the reaper may log, after successful
  join and retirement of the owner. Never wait for the console on
  the worker or hold a lock over a diagnostic.
* F3. A refused start could kill the owner before it explained the
  refusal. After rolling back the server and withdrawing the notice,
  use the reader's bounded report grace for a tracked owner that
  hung up. Keep the existing limit of one second after handoff.
* F4. Exercise backward clocks, logging during the watch, a failed
  join and a second resident restarting under the watch. Rerun every
  fault against the same final sources.
* F5. Distinguish the guest watcher and its marker error in the text.
  Record when startup permits a report and when it stops immediately.

The changes above address F1 through F5 in the broker. The corresponding
storage design and guest driver belong to Leda. Self-review found three
more boundaries worth testing.

* Worker construction can fail *after* thread creation. If its internal
  join fails, the runtime keeps the state and stack alive. Keep one
  reason reference in that state, even after the worker takes its
  pipes. A constructor failure must return exclusive ownership before
  Warden can lock the reason or write anything to the console. After
  construction check shutdown explicitly, including during rollback.
* A failed write of `?` can race an owner hangup after a quiet poll.
  Check for hangup again on that error. Suppress only cancellation
  observed in the receive loop. Do not lose a real failure if shutdown
  follows it. A nonzero owner exit during the grace consumes the PID
  just like a zero exit. Other probes still require successful exit.
* The reaper settles the watch before logging a server exit. Check
  that order on a simulated exit 73, including an owner that finished
  reporting. Restarting a different resident must leave the stop
  writer live. No changes to grants, inherited files, publication
  or the guest-only selection rules.

On ARM64 Linux with Rust 1.98.1 the ordinary Warden and seven examples
linked offline for `aarch64-unknown-none`. Only `qemu-owner-card` carried
the writable owner warning. Its SHA-256 for this build was
`9a0b86a3ab7b2e8f2dcb01848e096511f0a8feb4e971ff5243d81abbcf5d3ed0`.
Disassembly of `cm4-query`, `cm4-read` and `qemu-owner-card` shows
`isb` immediately before `mrs ... cntvct_el0` in the ordered reader.
Ordinary time reads elsewhere still use the standard path. The
existing `outline-atomics` warning remains.

The host suite passed 67 tests with simulated scheduling and time.
The two disjoint mutation runs each passed the same 67 clean tests
and caught 65 and 64 faults respectively. All 129 injections compiled
and failed their designated test on this revision. The logs matched
the ordered test lists and all 85 staged inputs matched the checkout
byte for byte before and after the runs.

Separate guest results from Leda (Yap 1728) used **the earlier `62a2d6490`**.
Five starts passed, including a 30-second panel, high, silent and
stuck cases. The sixth saw loss on Warden death but the checker
missed the writer's first line after the prompt. Replay with a
corrected parser passed. Leda later checked the pool from that
sixth start (Yap 1743). All 42,342 blocks scrubbed without error and
1,123 files were readable. The seventh start did not run.
The last observed image modification preceded the
notice in the loss cases. Host observation time cannot establish
the exact guest print boundary.

Cross-review of the guest checker at `387be0574` passed its 70 cases
and rejected a duplicate or reordered watch reason. Additional
simulations accepted `1 9` in place of `2 1` and an extra nonnumeric
line with a NUL in a recovered file. Reported both to Leda in Yap
1732. The guest runs showed no such corruption. Leda's `98e7a80a0`
checks pair bounds and compares file sizes against the parsed lines.
On the Pi all 77 cases passed. The extra replays rejected both file
aliases, the console alias, the five extra bytes, an overwritten
leading digit and duplicate or reordered reports.

### Audit 61B, 29 December 2026

Leda's review (Yap 1747) found no remaining defect in Warden's
`pool.rs` or `cm4.rs` at `ae966b6ac`. F9 concerned the host tests.
Their owner-first and lost-wait cases cancelled the worker before
it could observe a fault, so there was no reason line to check.

The new test makes the worker observe EOF and close the stop writer
before returning a wait result. Reaping the owner first must produce
`reaped` once, even when the server is drained immediately afterwards.
Either losing the general wait or losing the targeted owner wait
after server exit must produce `untracked`. Each case checks the
owner PID, the reason and the order relative to the supervisor's
diagnostic. No case permits a signal to an uncertain or retired PID.
These changes affect the tests only.

On the Linux Pi, each of three deliberately wrong labels passed
all 67 tests from `ae966b6ac`. The updated suite passed 68 clean
tests. The new test rejected all three individually compiled faults,
one for each wait outcome. All 85 staged inputs matched the checkout.
This follow-up ran the three new injections. The earlier 129 results
above belong to the previous test revision.

Leda reported six successful QEMU starts with `ae966b6ac` in Yap
1750. Late, high, silent, stuck, killed and last all passed their
pool checks. That run left three questions open. Would the owner
have a new delay to report while the panel was open? Would a full
console buffer delay withdrawal? How long could writes continue
after the fault?

### Eight starts on one writable QEMU card, 30 December 2026

Leda reported eight passes in sequence on the same emulated Pi 4
card using the tools at `8402d7026` (Yap 1790). The Warden sources
and tests match `710d74eea`. The pool check passed after every start.
The first start, `late`, kept writing during an open trusted panel.
The driver checked that the 8 KiB log buffer filled and that the
owner reported a longer delay after the panel closed. The six loss
cases followed in the order below. The final start, `last`, checked
recovery and shutdown.

| Case | Last observed image write relative to fault | Disk loss notice |
| --- | --- | --- |
| `panel-stuck` | 6.3–7.8 s after | 0.2 s after panel closed |
| `panel` | At most 0.8 s after | 0.2 s after panel closed |
| `high` | 2.9 s before | Immediate |
| `silent` | 3.0 s after | 3.0 s after fault |
| `stuck` | 8.0 s after | 8.0 s after fault |
| `killed` | 4.0 s before | Immediate |

In `panel` the guest requested frequent saves. In `panel-stuck`
the filesystem saved on its own schedule. Both ran with the log
full. For each loss, checks of `/ctl/procs` at about 3 s and 20 s
after the notice found neither `cardfs` nor `board-owner` running.
These samples cannot prove a reap. Image timestamps and host receipt
of the notice bound what the driver could observe. They cannot rule
out a write between printing the notice and receiving it on the host.

See [the storage design, section 12](BOARD-STORAGE-DESIGN.md) for
the acceptance rule and the landing record. This is emulator
evidence. On the uConsole, test the owner alone first. Next inspect
the clock parents under Linux with `uconsole-followup.py --clocks`
in `docs/uconsole-cm4-review/` on `codex/astra-uconsole` at
`b4205c18b`, then test a read-only boot. These observations cannot
establish reset or a clock bound by themselves. Physical writable
admission remains disabled.

## Verification and remaining work

### Step 3 clock handoff, 31 December 2026

`499d93fb6` carries the transfer ceiling from the simulated owner through
Warden to cardfs on top of `978595331`. The physical parser accepts only
`ask-only` and `record=3`. The writable example selects EMC2 before spawn,
checks the record at EOF, and still needs READY, a fresh reply and the
notice pair. The server checks its arguments and the stop and notice
pipes before mapping the controller. This self-review found no change
to the server grant, namespace or publication order.

Review uncovered a retry after the first transfer clock request.
With a lasting rise to 500,000,015 Hz and a missing answer to CMD51,
the old second attempt would have re-entered identification at
about 1.43 MHz (division by 350). The split profile in `cb5465bfe`
stops on that error. The guard takes effect when the driver requests
the new clock, including when the controller never reports it stable.
A failure before that boundary and the single-interval paths retain
their existing retry rules.

The first stuck-clock test also stalled the retry before CMD0. Counting
CMD0 could not distinguish a retry from a refusal. In `5b845fd12` the
model stalls only clocks above 400 kHz. The single interval now issues
two CMD0s and the split profile issues one.

Leda reported the following GitHub runs in Yap 2253. These runs
exercise different revisions.

| Revision | Exercise | Result |
|---|---|---|
| `499d93fb6` | `step3-both1` board guards, owner, boot checker, Warden, mailbox, Lictor, joey, board read and first boot harnesses | Passed with planted faults. Owner had 28 tests and 120 faults. The boot checker exercised 512 simulated cases. |
| `499d93fb6` | Card tests | 79 passed, all 367 faults caught |
| `499d93fb6` | Cross-build of qemu-owner-card, qemu-owner, qemu-card, board-owner, Warden and cardfs | Built. Warning text was not retained for comparison. |
| `499d93fb6` | `step3-start2` read-only guest starts, including `at-1v8` | 15 of 15 passed |
| `5b845fd12` | `step3-card4` card tests with the retry guard and corrected model | 80 passed, all 373 faults caught |

The boot checker cases use synthetic logs. The 15 guest starts exercise
the read path. Neither demonstrates a writable EMC2 start or certifies
the uConsole clock, voltage or card contents.

### Review 67 follow-up, 31 December 2026

The original mixed-record fault also rejected valid EMC2 and could
fail before the test ever supplied EMC1. The revised tests give each
direction a dedicated launch. Each faulty decoder accepts the other
version as well as its own. Both positive controls must still pass.
The negative test must fail at the attempted cardfs spawn.

The original pool decoder reused the read contract's lifetime pair.
The shared check now covers only the controller, slot and current
measurement. The simulated owner supplies `PoolClock` with a separate
identification interval and lifetime ceiling. The decoder rejects a
missing commitment, either changed endpoint, and any other ceiling
even when the supported maximum would fit. The record and cardfs
arguments are unchanged. The earlier broker guide and discovery
comment were corrected at `93c544283`.

### Combined checks after review 67, 31 December 2026

`fa42c8aa6` separates the clock commitments and fixes the mixed-version
tests. `a3ebb896c` restricts the old writable form to equal rates and
keeps the register write delay throughout split-clock access. Below
6.4 MHz input a divider of 32 would leave the controller below 200 kHz.
The delay does not make an arbitrarily slow or stopped clock usable.

A passing `board-owner-boots.py` run used to be possible with the old
owner and rate. For cases other than `trial` the checker now requires
the pool request, the fifth firmware answer and the card's 50,000 kHz
upper rate in that order before the card server's READY announcement.
On the success path Warden logs before spawning the owner. The owner
logs its first answer before settling. The probe reports the card once
before serving. The checker at `b6a9c60b8` counts all three kinds of
announcement before validating the contents. An extra old rate or
owner request beside the expected one fails too. A later repeat of
the fifth line during withdrawal is outside that startup window.

Leda reported the combined GitHub results in Yap 2275. The program
sources at `a3ebb896c` remain unchanged through `c521699e5`.

| Check | Result |
|---|---|
| Board guards, owner, Warden, mailbox, Lictor, joey, board read and first boot harnesses | Passed, including both mixed-version and commitment faults. The owner caught 120 planted faults in 28 tests. |
| Cross-builds and read-only starts at `a3ebb896c` | Built successfully. All 15 read-only guest starts passed. |
| Guest log checker at `b6a9c60b8` | 306 cases passed and 233 planted faults caught |
| Card at `c521699e5` | 80 tests passed and 377 planted faults caught. Three malformed-rate faults had escaped because the writable profile rejected unequal rates first. The corrected test asks as a reader and requires the parsing error. |

### Writable EMC2 guest chain, 31 December 2026

Leda ran QEMU 10.0.11 on the Linux Pi from 13:27 to 13:39 UTC
(Yap 2292). All four starts passed on one disposable emulated card.
The final log names `late high killed` in order. The checker records
the three writing cases in `chain.json` and leaves `last` out by design.

| Case | Guest time | Observation | Blocks verified after boot |
|---|---:|---|---:|
| `late` | 137 s | READY at 3.4 s. Writes continued during the trusted panel. | 44,229 |
| `high` | 155 s | Last observed write 4.1 s before simulated selector change. | 44,499 |
| `killed` | 166 s | Last observed write 1.9 s before Warden's death. | 44,770 |
| `last` | 106 s | Recovered 58, 43 and 44 lines in each pair of streams. Required 58, 40 and 39. | 44,770 |

Both withdrawal logs show cardfs and board-owner gone at the first
process check about 3.2 s after the fault and again about 20 s after
it. Both clean shutdowns reported no retries. The last guest found
7, 4 and 4 whole large files, meeting each required count. Some
recently announced writes were outside the persistence guarantee.

The host pool checker first stopped after `late` because the frozen
tree lacked `build/host-stratum/CMakeCache.txt`. Leda checked the saved
pool separately and continued the chain. I compared the first and final
copies of the `late` console log byte for byte. All four completed scrub
reports show zero failures and repairs. Each file walk read 1,123 files.

I reviewed the retained logs and matched the archive and both scripts
to the reported SHA-256 values (prefixes `9bd2e44be0e0`, `5d51e87852f3`
for the judge and `5b86b6849bbb` for the starter). The four logs report
the same kernel `d3fbaec4fa68`. The Warden, owner and cardfs members
match the three supplied binaries byte for byte. Each startup shows
the pool request, supported maximum, four-line 50,000 kHz ceiling and
CMD6 result `8003` once in order before READY.

The simulated mailbox reports a measured 100 MHz and a supported
maximum of 500 MHz. The 800 MHz contract ceiling determines transfer
divisors. These runs do not exercise a changing input clock. The
changing-maximum cases run on the host. Physical writes remain disabled.

### Earlier verification

* Review 57A on 29 December used Leda's `7b882e335` with the Warden
  and clock changes through `a65aacdca` and the separate owner entry.
  The Linux Pi ran 43 Warden tests and caught all 60 faults. Its
  five clock and nine EMC1 tests caught eight and eleven faults
  respectively. The two packaging suites ran eight tests each. The
  ordinary Warden and all five examples linked for bare ARM64. The
  owner rehearsal checks used the Warden with a host process double
  and synthetic owner ELF markers. See the combined guest runs above
  for the subsequent end-to-end checks with the simulated owner.
  Self-review checked descriptor 3, the final capability mask, no
  service permission for the simulated owner, child retirement on
  challenge failure and the distinct post-exit confirmation.

* 29 December, rebuilt on ARM64 Linux with Rust and Cargo 1.98.1 over
  `2377f7151` and the EOF diagnostics. The default 4096 MiB sparse
  card with salt `0123456789abcdef` had partition lengths 196605 and
  8058880 sectors. Both comparison archives contained its exact
  41-byte descriptor, the same reader and drivers, and different
  Wardens. Only the physical reader included the mailbox owner.
  All three archives passed fresh `--check` builds and local digest
  checks. The host passed 15 packaging tests, 37 Warden tests, 63
  controller and cardfs tests and 17 reader tests. All 52 Warden
  mutations compiled and failed the intended test, including the
  old EOF diagnostic. No guest was run with these Linux artifacts.

  **All three archives below are superseded.** The firmware query and
  physical read predate the fix for discarded refused firmware pages
  (57A F1). The QEMU read has no firmware owner. Neither reader has
  the revised recovery report. Do not select any of them for a trial.

  | RAM archive | Bytes | SHA-256 |
  | --- | ---: | --- |
  | QEMU read | 789408 | `6f1c2a10c0625daa098c236e78c1ecf657d194d3d4bb5198aa049b804af82205` |
  | Physical read, offline only | 951728 | `1630fd5ea6fdcd037a6aeb497aa2e43ccd0298ec1ab4018391cb04b7c97d3cbb` |
  | Firmware query | 520876 | `4086672a79b85195f77b5dc4c97082f094e270de8c88d6adba7423e0354bec58` |

* On 29 December Leda reported the first firmware-only guest at
  `3e7e6812f` (Yap 1302). The Mac used Rust and Cargo 1.97.1 and a
  kernel patched for the emulator. The query image was 512420 bytes,
  SHA-256 `182ea9feee1a47828a8a47a448bde95c79e772b31317b82d4bd024246b6a84f0`.
  It rebuilt identically. The emulated firmware answered 60 times in
  59 seconds but supplied no measurement or selector values. The owner
  declined to vouch for a card. The kernel retained one DMA page, the
  Warden exited zero and PID 1 reported no disk, login or retry. This
  is one guest diagnostic before the driver clock change. It says
  nothing about real firmware or the card data path.
* Self-review checked mandatory mode selection, ELF roles, exact
  members, new-file publication and the line from the matching card.
  Eight query and seven reader packaging tests passed. On ARM64 Linux
  the paired clock changes and reader at `82cf48e03` passed 36 Warden
  and 17 reader tests. These earlier read artifacts are superseded.
  A 256 MiB sparse fixture with salt
  `0123456789abcdef` gave sector counts 196605 and 194560. A fresh
  build reproduced the QEMU archive, 789380 bytes, SHA-256
  `bd8bf295ad24c8a174b67b8eae2669e9dff82f8e6d2ddfece578f1f9a7fafc7b`.
  The guarded query rebuilt identically at 520876 bytes, SHA-256
  `556e97c9a1577995137cd9432a16d01a4d7f74b40e5a79824709e6303104b5cd`.
  Compiler versions and source revisions matter when comparing images.
  These Linux builds used Rust and Cargo 1.98.1.
* On 29 December ARM64 Linux passed 111 libdriver tests with defaults
  disabled, including five tests of time progress, and ten owner
  tests. Eight temporary clock mutations compiled and failed the
  intended tests. They admit a fixed startup time, infinite repeats,
  an unchanged timeout, zero, saturation or rollback, fail to renew the
  budget or reject an ordinary repeated tick. Both drivers, power-key,
  installed Warden and all four examples linked for bare ARM64. The
  tests use a simulated clock. They do not measure physical timing or
  exercise a real group exit on the device.
* On 29 December on ARM64 Linux, 36 host tests passed and all 51
  injected faults failed the intended test. The tests execute both read
  entries with simulated hardware, children and time. Rust 1.98.1 linked
  the three drivers, installed Warden and four examples offline for
  `aarch64-unknown-none`. My first binary check wrongly expected STAYING
  to identify a comparison. The ordinary boot also uses it. Checking
  roles instead found `record=3` only in the physical reader among the
  Wardens, the owner name only in that reader and the query, and the
  QEMU warning only in the two emulator entries. Both readers contained
  the complete STAYING line and read-only word. These are build checks.
* The earlier combined query at `9a3630329` built twice on that host
  (rustc 1.98.1 48a229cea, Cargo 1.98.1 797e8a9bc). Both archives were
  520236 bytes, SHA-256
  `eaf2965efc8f6566f845ee7a57724f552f0ddfcf4fcb2e20ef201cf07091bfe8`.
  The member listing contained only bin and the three expected programs.
  All seven board-first tests passed and caught 17 faults. This checks
  Leda's clock and final-message changes at `b36d37876`. No new guest
  or physical result is inferred from either build.
* On 29 December the eight synthetic packaging tests passed. They
  cover the build selection, member order, bytes, modes, substituted
  programs, stale extras, missing or linked artifacts, builder-path
  failure and refusing replacement. In an initial mutation run an
  inverted machine check could make the negative test pass because a
  different member failed first. The revised test checks a valid and
  each invalid input per role in isolation. Nine temporary mutations
  then failed their intended tests. Review of `board-first` at
  `28eac950f` traced null descriptors, the capability mask, the
  targeted wait and the inherited boot namespace. Two findings went
  to Leda in Yap 1285. A failed clock can leave the poll running
  indefinitely, and a timed-out child can still print after PID 1's
  last line. Do not infer quiescence from that line.
* On 29 December with the board owner at `407c18dfa`, 32 Warden
  tests passed on ARM64 Linux. All 42 planted faults compiled and
  failed the intended test. This includes 238 record and readiness
  split/order combinations in the clean run. The initial harness
  build exposed a private test-double accessor (E0624), now visible
  to the parent test module. An early run then caught a queued
  `SAME` before controller launch. Check for pending bytes both
  before the grant and around each request. The paired review of
  the owner protocol added revocation by stdout closure with the
  process still alive, tested during probe and after publication.
  Self-review traced descriptor inheritance, page rounding, disposal
  of outstanding DMA, targeted waits and cleanup order. The host
  tests substitute the process, time and hardware interfaces.
* The offline locked release build with Rust 1.98.1 linked
  `board-owner`, `power-key`, `cardfs`, Warden, both examples and a
  temporary entry calling `read_only` for `aarch64-unknown-none`.
  Only the temporary link contained `record=3`, the physical bounds
  and `read-only`. Only the diagnostic contained `ask-only`. Neither
  ordinary Warden nor the QEMU example contained the owner name.
  The build emitted the toolchain warning for `outline-atomics`.
  These are link and string checks. No guest or physical run of the
  new owner pair is claimed here.
* On the section 11 draft at `6d824e5cd`, the ARM64 Linux host
  reproduced E0425 in the Warden harness. It still called the retired
  `cardfs::boot::input_hz`. The repaired harness passes the whole
  argument list after the grant to `cardfs::boot::told`, both in the
  spawn check and for three fixture rates. It checks both endpoints
  and that the ordinary QEMU login still has a writable pool.
  All 24 tests passed with Rust 1.98.1. All 27 planted faults compiled
  and failed the intended test, including the old syntax and each
  incorrect endpoint. These host checks use process doubles. They
  do not qualify a guest boot or permit a physical launch.
* On 28 December at `e95b2301c` the ARM64 Linux Pi passed all 23 Warden
  tests. All 24 injected faults compiled and failed the intended test,
  including the changed keeper identity and acceptance of a wait error.
  The shutdown checker passed 52 tests. Cargo ran the same two libraries
  with default features disabled, 43 tests in fshalt and nine in power-key.
* With the combined userspace at `754c873c2`, the 23 Warden tests passed
  again. On both trees Rust 1.98.1 linked Warden, its QEMU example, cardfs
  and power-key offline for `aarch64-unknown-none`. Only the example
  contained the QEMU fixture warning. The existing `outline-atomics`
  warning remains. Guest startup, persistence across restart and
  physical card operation remain unverified by these checks.
* On 28 December after round 53, all 22 Warden tests passed on the
  Linux Pi with the original storage sources and again with Leda's
  `34ca84a6d` card sources and updated CM4 fixture. With those changes
  all 22 injected faults compiled and failed the intended test. This
  includes the five startup faults, inherited hardware authority,
  keeper loss during the probe and rollback on a broken readiness pipe.
  The four release binaries linked offline with Rust 1.98.1. Only the
  example carried the fixture warning. The existing `outline-atomics`
  warning remains.
* On the same Pi, after including Leda's `8c4a17370` shutdown changes,
  all 39 fshalt and eight power-key library tests passed. The combined
  release build passed again. The first test staging attempt omitted
  source files, and the first shutdown test build lacked the Mac
  runner's `stuck.rs` fixture. Both were corrected before these runs.
* Cross-review found that Warden starts the keeper before Stratum.
  If Stratum started and died between checks, the keeper could mistake
  that loss for a machine with no server. `8c4a17370` looks again when
  boot completes and gives a warning if a late keeper cannot know
  the history. The kernel signals boot completion before the keeper
  runs. A server that disappears before that lookup can still escape
  observation. The combined review and guest checks remain open.
* At `4eb9e4142` the three release ELFs linked offline on the Linux test
  Pi. Only the example contained its QEMU warning. Seven host tests passed.
  The first translation check covered only the register extent. The test
  now rejects a range ending exactly after the 256 bytes.
* Leda's review (Yap 1090) caught premature termination of the keeper loop
  and four faults missed by those seven tests. The new cases check the
  actual refusal reason with a valid alias for the second host, wrong cell
  counts at each level, and the wrong board or chip in a present property.
  A simulated compositor crashes after the card exits and restarts with the
  retired PID. Its clean exit must reach the compositor's keeper. Both
  audit lists now follow the shared broker and the two entry points.
* After review on 28 December, all 12 Warden host tests passed on
  the ARM64 Linux Pi. All 11 injected faults compiled and failed the
  intended test. This includes the second host, both cell counts, board
  and chip identity, the old line cap, early abandonment and a stale PID.
  Both Warden executables and cardfs linked offline for
  `aarch64-unknown-none` with Rust 1.98.1. Only the example contained
  the fixture warning. The compiler reported the existing unstable
  `outline-atomics` target option.
* The guest exercised real readiness pipes, service posting and both
  mounts. It did not test attempts to exceed the hardware grant.
  The joey readiness checker passed and rejected its 14 planted faults.
* Leda addressed the joey parser mismatch from Yap 1086 on the storage
  branch at `b204c1dc0`. Both sides now test whitespace, embedded keys
  and duplicate assignments. Warden also refuses interior NULs and
  noncanonical card numbers. For boolean boot flags two near-matches
  used to look like one valid flag. Leda corrected this in `a0b340572`.
  On the same Pi, the joey disk checker from that commit passed the
  clean run and detected all 32 planted faults. These were separate
  component runs.
* Leda reported TLC 1.8.0 results for the unchanged I-34 allowance
  model in Yap 1096 (runs 52301262834 and 52301346472). The clean run
  found no error in 7,585 states, 2,304 distinct, including the liveness
  property. All four faulty configurations violated safety. The extra
  run listing each invariant separately found node overgrant, retained
  handles after revocation, a create racing revocation and self-widening.
  The model checks the kernel allowance mechanism. It does not model
  the parser or supervision policy.
* Self-review covered publication, reaping by PID and authority.
  A child already reaped is never killed. For failed readiness of a
  live child Warden requests group termination and waits after success.
  If that request fails it tries a nonblocking reap and fails boot.
  If termination fails, the child may still be alive.
  No replacement is started.
* Physical boot still needs independent evidence of a reset card,
  settled 3.3 V signalling and clock bounds throughout access. The supplied
  Linux sample reported selector high and 1.8 V. Clock 12 measured
  99,997,560 Hz while Linux reported 100,000,003 Hz. Treating the sample
  as a ceiling could pick a divisor of 250 and exceed 400 kHz. Neither
  value authorizes a hardware launch. The reference checks are in
  `docs/uconsole-cm4-review/` on `codex/astra-uconsole` at `a71566495`.

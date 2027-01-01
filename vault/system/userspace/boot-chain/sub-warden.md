---
id: sub-warden
type: sub
title: "The warden — the hardware broker, and the one grant nothing re-derives"
parent: moc-userspace-boot-chain
code:
  - usr/warden/src/main.rs
  - usr/warden/src/lib.rs
  - usr/warden/src/card.rs
  - usr/warden/src/board.rs
  - usr/warden/src/cm4.rs
  - usr/warden/src/pool.rs
  - usr/warden/src/write.rs
  - usr/warden/examples/cm4-write.rs
  - usr/warden/examples/qemu-owner-write.rs
  - usr/warden/examples/qemu-owner-card.rs
  - usr/warden/src/notice.rs
  - usr/warden/examples/cm4-query.rs
  - usr/warden/examples/cm4-read.rs
  - usr/warden/examples/qemu-read.rs
  - usr/warden/examples/qemu-owner-read.rs
  - tools/host-tests/warden-owner.rs
  - usr/warden/examples/qemu-card.rs
  - usr/warden/examples/qemu-silent-card.rs
  - tools/test-warden-card.py
  - tools/host-tests/warden-card.rs
  - usr/warden/Cargo.toml
audit: hard
guarded-by: [inv-i34, inv-i15]
validated-by: [prose, gate-smp]
locks: []
hazards: []
abis: []
design:
  - docs/BOARD-STORAGE-DESIGN.md sections 4, 6-8 and 11-13
  - docs/BOARD-MEMORY-DESIGN.md section 20
  - docs/BOARD-CARD-WARDEN.md
  - docs/BOARD-CARD-LOSS.md
  - docs/POWER-DESIGN.md section 7
  - docs/MENAGERIE.md sections 3-6
  - docs/COMPOSITOR-SUPERVISION.md section 3
  - docs/NET-SUPERVISION-DESIGN.md section 3
created: 2026-08-04
updated: 2027-01-01
---
## The two writers for the card (2026-12-29)

Before driver discovery, validate joey's profile and the empty FIFO
pair by identity and direction. The Warden alone holds the stdin
writer for [[sub-cardfs]]. On a boot with both disks on the card,
the two processes share a second writer only at startup. Neither
ever writes. Retire the notice writer on 4 immediately after the
readiness write, on success or error, or on earlier rollback. Never
close it again, even if a later open reuses that slot. Only cardfs
holds the notice writer in service. An unrelated diagnostic can
block Warden without holding up EOF when cardfs exits. A confirmed
exit or loss of tracking retires the stdin writer before reporting.
Never signal an uncertain PID.

Keep the reader on 3 even after withdrawal. The initial Lictor and
every restart receive only that end. Only cardfs gets the writer.
The compositor and keeper get neither. The host checks substitute
hardware and child processes. Receiving a descriptor alone does
not draw a warning. The harness exercises a fixture-enabled launch
and a plain one, including keyless keeper retries. On ARM64 Linux
all 57 tests passed and the six new notice faults were caught.
After audit 60 the same suite on the Mac checks descriptor 4 at
publication, stdout close, logging and the first wait. All 57 tests
passed and all 98 faults were caught. See BOARD-CARD-LOSS for the
remaining gates.

## Private RAM write comparison (2026-12-31)

Only `cm4-write` pairs the physical receiver with `cm4-write-owner`.
The separate `qemu-owner-write` has a simulated owner with no hardware
allowance. Both require RAM, the card notice pair and distinct request
and report pipes. Keep the two EMC2 words from [[sub-emc1]], attach only
the notice writer to cardfs and hold its unique stop writer locally.
The notice writer in Warden closes immediately after attempting STAYING.
A single watch thread renews at two seconds and checks the keeper,
owner, server, request pipe and ordered clock throughout each exchange.
Take one `?` after at least 30 seconds. A renewal already under way
cannot answer it. Only a fresh SAME lets Warden reply WRITE and close
stdout. Early EOF, more data, death or lost observation ends the run.
Drop the stop writer before attempting termination or any diagnostic.
Check SAME again after a clean server exit. PID 1 checks health and
enforces the permitted writes. See BOARD-CARD-WARDEN section 13.

Check the age of the answer again immediately before STAYING and
WRITE. The age must be nonnegative and strictly below two seconds.
The ordinary watch accepts equal adjacent timestamps but an idle wait
must advance the clock. The host transcript moves the clock after
the answer timestamp, between watch samples and across one idle wait.
Before starting cardfs, reject a probe clock sample older than the
last owner startup sample. After the first SAME, require that the
30-second interval fit in the clock before publishing STAYING. A
deadline exactly at `u64::MAX` fits. Each refusal checks the diagnostic,
cleanup of the children already started and the absence of an
unauthorized report. See the clock checks in BOARD-CARD-WARDEN.

## Writable QEMU rehearsal with an owner (2026-12-29)

Only `qemu-owner-card` combines both disk selections, an empty
`thylacine,qemu-card`, an empty `thylacine,qemu-owner`, one scenario
and the validated notice pair. Reject the read and forced death markers.
This example runs normal discovery and keeps the ordinary live shutdown
keeper requirement. Give the simulated owner only the private record
writer and its standard streams. The owner checks the scenario. Validate
the record through EOF against the resolved controller and require READY.
This guest requests `pool-record=3` from the simulated provider. Select
`Contract::Pool` before reading the pipe and accept only the two EMC2
arguments from [[sub-emc1]], with `notice=3` attached on a distinct pipe.
`owner_pool` requires both QEMU markers and a scenario before requesting
EMC2. The scenario reader runs before the first simulated answer.
EMC1 always yields all three read-only arguments. Neither record can
choose the contract. The two mixed-version tests each submit one wrong
record. Each planted fault accepts both versions and must reach the
server launch with the wrong record. Refusing a valid record fails
the positive controls. Watch the owner during
the probe and demand a fresh SAME with the keeper and server still live.

Before publication, move the only server stop writer and both owner
streams into a dedicated service worker. Never reset the last good
reply time during handoff. Refuse publication if another check is
already due. The worker takes its state once and holds no lock while
polling. It checks idle output, waits two seconds between proofs and
allows eight seconds for a whole reply. It drops the stop writer before
reporting failure to the runtime. No console access or child wait on
that path. A blocked log can delay reaping, never a scheduled worker's
withdrawal of the slot.

Use ordered counter reads throughout the CM4 checks. In the example
suppress panic output before launching any children. Worker state owns
a second reference to a per-launch reason until shutdown frees it.
The worker closes the stop writer before storing a static error under
the reason lock. One thread owns all waits. On loss it cancels and
joins the worker before reading that reason. Hold no lock across
a wait, signal or log. A shutdown error forces silent group exit.
If construction fails, require exclusive ownership of the reason
before proceeding. A timed-out constructor can retain its state when
its own join fails. In that case also exit the group silently.

On failed startup unwind the server and withdraw the notice writer
before allowing a tracked owner up to one second to explain a hangup.
Skip the grace for an open pipe unless it already moved to the worker.
In service allow the same grace after confirmed server exit. Stop a
still tracked owner, then report any watch failure before the cardfs
loss line. A nonzero exit is still a positive reap. Never signal an
uncertain or retired PID. Cancellation alone is quiet. No card
replacement. Keep the notice reader for Lictor restarts. Process
death closes every Warden writer.

After audit 61, the ARM64 Linux host passed 67 clean Warden tests.
All 129 compiled faults failed their designated test on the same
sources. These tests simulate time, pipes, scheduling and child
exits. The bare ARM64 Warden and all seven examples linked offline.
The ordered clock helper in the CM4 query, read and writable guest programs
contains the instruction barrier.

After audit 61B the host also schedules owner EOF before the wait
result. An owner reaped first gets one `reaped` report. A lost
general wait or a lost targeted wait after server exit gets one
`untracked` report. Check the reason before the ordinary reaper
diagnostic in all three orders. All 68 clean tests passed on ARM64
Linux. The new test caught three wrong labels that the earlier
suite accepted. During a trusted episode a Warden log can still fit
in the shared 8 KiB buffer. Demonstrating a blocked log requires
exhausting that space.

On 30 December Leda reported eight consecutive QEMU passes on one
writable card with the tools at `8402d7026`. The pool passed after
each start. Both panel loss cases filled the log before the fault.
The notice arrived 0.2 s after the panel closed in each case.
Following each of the six losses, neither server nor owner appeared
in the two later process checks. See BOARD-CARD-WARDEN for timing
and limits of the observations.

This grants no hardware to the owner. Physical writable admission
still needs a real owner, exclusive page grants and the evidence
required by BOARD-STORAGE-DESIGN §§11–12.

## Private CM4 runs from RAM (2026-12-29)

The only entry for the diagnostic is the `cm4-query` example. It starts
[[sub-board-owner]] alone with `ask-only`. No ordinary driver discovery,
card binding, fd 3, login or restart runs in that profile. Its successful
exit means that the observation ran to completion. The query cannot
establish a reset card, settled signalling or maintained clock bounds.
The owner samples up to 60 replies, starting no new iteration after
a minute. Warden retains its separate 75-second limit after READY.

`board.rs` validates the CM4 root, mailbox phandle and SoC translations.
The grant exposes a 64-byte register window at 0xfe00b880 in a 4 KiB
page shared with VCHIQ and USB. Neither can receive that page here.
The owner allocates one DMA page. The 4 KiB limit applies per object.
The kernel sets aside the backing of a page whose address it told to
this driver, including after a timeout or exit ([[inv-i15]]).

Only the private `cm4-read` example calls the physical read entry.
Check the slot, its clock and both supplies before spawning.
Start the shutdown keeper, then the owner. Only it inherits the record
writer at fd 3. Check [[sub-emc1]] through EOF and require exact readiness
with both children live inside a single deadline. Then grant cardfs its
own page and the read-only profile. Monitor the owner's stdout through
probe and service. A hangup revokes the record even when the owner is
alive. A single question and fresh answer gate publication. Renew the
check every two seconds of service, watching the keeper and server
throughout. Vote 46 gives each SAME exchange one strict eight-second
deadline, including publication and the last check. This leaves room
for an outstanding firmware query and the fresh one, three seconds
each. A partial reply never extends it. A clean server exit during a challenge
still requires an additional answer after exit. The reader checks Warden
after each read and withholds its verdict until the final exit check.
Stop the consumer first on failure, never signal an uncertain PID and
never restart or reassign a grant. For
timing, self-review and test limits see `docs/BOARD-CARD-WARDEN.md`.

The `qemu-read` example alone requires the empty chosen property
`thylacine,qemu-read`. It grants no mailbox and supplies a synthetic
100 MHz and 3.3 V to the same read-only server. Keep this example out of
physical archives.

Of the RAM entries, only `qemu-owner-read` accepts the empty
`thylacine,qemu-owner` marker. Give its example owner an empty
allowance, no capabilities, no posting permissions and the same record
writer at fd 3. The owner reads its own scenario. Only the writable
owner example above also accepts these two properties. The RAM rehearsal
reuses slot resolution, EMC1 validation, the read-only profile and every
liveness check. Neither
example can be selected as fallback on failed physical discovery.
Only the owner rehearsal with the good scenario accepts an empty
`thylacine,warden-dies` marker. It exits without unwinding after
three seconds of published service with cardfs live. An earlier server exit
invalidates the exercise. Require separate evidence of the server's
exit from the orphan adopter. Its process listing excludes zombies
and cannot certify reap.

All comparison entries reject login disk words and the login fixture
marker. They need a live keeper, exact STAYING followed
by EOF and successful service exit. A timed wait without clock progress
voids the run. The first program must close its service connection and
check Warden's own exit before accepting data.

Report missing or malformed provider properties with the checked path,
and wrong cells with their length and up to 32 bytes of hex (64 for
`/soc/ranges`, enough for four complete translation rows). Include
root identity and status, bus cell widths, SoC ranges and the mmc0
alias. Check the physical slot base during translation while both
properties are live. Report both ranges and reg on failure. Use the
original bytes, never a second lookup or raw console text. Report
the actual phandle names and values on each offending node. Preserve
both name flags with the validated ID so a duplicate found after sorting
can still be shown as the four original big-endian bytes.

Skip disabled optional siblings silently on success. If the slot
search ends with no host, distinguish missing and empty buses from
rejected status and missing or different compatibility. Keep only the
first 256 formatted explanations across buses and count omissions.
The output bound must never truncate the search.

After a failure unwind the server first. Only on owner stdout hangup, poll its tracked PID for up to one
second to let its error report finish. Reaping or losing the PID removes
it from cleanup. This cannot change failure into success or retry a grant.

On a closed reply pipe identify the owner or cardfs and the expected
READY or SAME. Incomplete lines followed by EOF fail just like immediate
EOF. A malformed line remains a separate error. Neither path retries,
publishes a partial result or infers child death from pipe closure.
At `3476b4ca3` both QEMU controls passed. A late owner stall voided
a byte-perfect comparison on Warden exit. Three other losses during
service produced EIO first. The reader's separate check for Warden
death after a read is covered by a host test. See the ten guest results
in `docs/BOARD-CARD-WARDEN.md` and [[sub-board-owner]] for coverage
and limits. No physical slot result follows from these runs.

At `5a1bd7507` the query completed 60 observations on the emulated Pi.
It had no slot grant and no usable firmware measurement. In two
`slow-after=3` runs the reader lost the server before the owner gave
its reason. A harness that searched for VOID after that reason missed
the earlier verdict. Check the order of the failed read and explanation
in the complete transcript. See the 57B results in
`docs/BOARD-CARD-WARDEN.md` for hashes and the corrected replay.

In review 57C, the disabled-slot and conflicting-mailbox controls
at `f1ed34b38` printed the checked bytes in QEMU and stopped before
launching the corresponding driver. Simulated card removal produced
one complete read error and one permanent failure on normal client
close. Owner loss can instead interrupt cardfs before its report.
A clean report cannot replace Warden's final success. The serial
regression and all ten results are in `docs/BOARD-CARD-WARDEN.md`.

## Required card storage (2026-12-28)

The ordinary entry point refuses a card boot until a trusted board owner can
supply the clock bounds and line voltage. The separate QEMU example requires
the empty marker in `/chosen` and the complete pair of card disk arguments.
No flag on the installed warden enables the example.

The broker reads the enabled CM4 EMMC2 child below its simple bus, verifies
`mmc0` and translates its single 2/1 register tuple through the bus range.
It passes one resolved grant to the descriptor and allowance builders
([[inv-i34]]). The descriptor names 256 bytes, the actual allowance one
page wholly inside that range. Polling needs no IRQ or DMA. Only the server
maps registers. The two words behind its descriptor describe the controller
input rate bounds and the signalling voltage.

After ordinary binds succeed a card boot requires a shutdown keeper
([[sub-shutdown]]). Reuse one live, ready power key. If none bound,
Warden alone can select the internal `thylacine,shutdown` manifest.
It launches `power-key` with `POWER`, `TCB_DIAL` and an explicit empty
allowance. This is a narrowed leaf with no hardware creation or posting
right. Its `READY` promises an open writer on `/ctl/power`. A clean exit
is also restartable within the usual budget. Each restart repeats the
same grant. The regular PL061 policy is unchanged.

Both the synthetic node and its manifest take the identity from
`libdriver::manifest::SHUTDOWN_KEEPER`. The driver's
`power_key::without_a_button` checks the decoded grant. The host test
executes that check on Warden's actual descriptor at each launch.

Every cardfs launch uses a private pipe at stdin. The only writer
belongs to Warden until withdrawal, reap, loss of tracking or Warden
death. Only the writable owner example moves it from Child to a worker. Keep it through other services' restarts. Never write, pass it
on or keep a duplicate. On a failed wait release it before logging,
even during a nonblocking drain. An empty poll preserves ownership.
The watcher in [[sub-cardfs]] must terminate the group on loss.
Reparenting alone leaves the grant live. An unscheduled Warden can retain
the writer. See `docs/BOARD-CARD-LOSS.md` for the separate warning.

For a negative test only, replace `bin/cardfs` in a private
QEMU image with `qemu-silent-card`. It keeps the readiness pipe open,
logs ticks through the kernel and never touches the slot. The ordinary
Warden must time it out and joey must reject the boot. There is no
runtime switch, manifest or installed path for this fixture.

Outside the EMC2 entries Warden supplies `emmc2-hz=<least>-<most>` and the
signalling voltage. The host test passes all words after the grant
to the real cardfs parser. The fixed-rate QEMU example must give the same input
rate at both ends and leave the pool writable. The physical
read test in BOARD-STORAGE-DESIGN §11 requires `read-only` as well.
Warden then waits for cardfs to post `/srv/card` and say `READY`, checks
both children for exit, then reports its own readiness (`STAYING` without
a display). A failed card start or failed publication rolls back the new
keeper. Only a zero result from the targeted nonblocking wait counts
as live. On a keeper exit or wait error during the probe, Warden stops
the card without signalling the unconfirmed keeper PID. A timeout or
bad line from a tracked required service triggers termination before
the diagnostic. On loss of tracking at readiness, release the Child
without another wait or signal. That closes the server's stdin writer.
The untracked keeper can outlive Warden and must never be replaced.
On card start failure an inner diagnostic can delay return to the
caller that rolls back a newly started keeper. That keeper holds
no slot. On publication failure, Warden stops the server and rolls
back only the keeper started here before logging.
The success line follows publication to joey but still precedes the
first supervision pass. The writable owner example keeps
slot checks on a separate thread. Steady-state logging itself
has no progress bound. Publication
does not guarantee that either child survives. The card PID is watched outside
the restart set. The sole client's existing partition files cannot follow a
new server. On a card exit, `reap` retires that PID before any other wait
or spawn, distinguishes clean shutdown from failure and drains the current
round. The machine needs a restart to regain its disks. The message
is a log line. Aurora's primary display suppresses it under `logserial 1`.
Warden has no power keeper exception (DISPLAY-MODES section 3.5).
Warden continues
to supervise the compositor, network and power key on their existing
budgets. The card boot's failure status survives PID reuse. Warden returns
1 once nothing remains to keep. See `docs/BOARD-CARD-WARDEN.md` for the
regressions and guest checks.

## Trusted graphical seat bootstrap

The GPU/input gather manifest starts [[sub-lictor]] with its physical function
grants and seat-service role. After Lictor reports READY, Warden starts Tapestry
(`/bin/tapestryd`) as a separate leaf with only the DMA budget and normal-client
designation. It
waits for both services before reporting the graphical bind ready. Startup failure
reaps the relevant children before bounded retry. The narrowed-driver no-child
rule is unchanged: Lictor does not spawn the compositor. Runtime owner death
fails authorization closed: each incarnation is designated afresh by the kernel.

## The compositor keeper (2026-12-15; COMPOSITOR-SUPERVISION.md section 3)

A warden that started the compositor stays resident to keep it (votes M86, M93).
After the bind phase it writes `READY` on its stdout, which init gave it as a
pipe (fd 1; 0 and 2 are `/dev/null`), closes that descriptor, and waits for any
child (`t_wait_pid_for(-1, WAIT_PACKED)`). The compositor's exit is fed to
`libdriver::Keeper` ([[sub-libdriver-discovery]]): exit 0 stops the keeper; a
crash restarts it (`Kept::begin`) under the driver budget
(`RESTART_LIMIT`, `backoff_ms`), and an incarnation that served 60 s first clears
the count (vote M92); an exit `EXIT_REFUSED` (the seat broker refused its
connect, so the seat could not designate it) is retried on the same back-off
without counting, for 30 s from the first refusal of a run, then counted once.
A Lictor started after one that crashed, or that warden ended with a compositor which
never became ready, is told so by a second argument (`RESTARTED_ARG`; [[sub-lictor]]).
Each restart cuts the descriptor and DMA-only allowance from the gathered grant
again, and the kernel designates the new incarnation only while the seat is
NORMAL with no client. When the budget is spent the warden says so and
exits 0 if no other service needs it to stay. The display stays Lictor's. Any other resident child that exits (Lictor, netd)
is reaped and named, never restarted, but for the drivers below. A warden with nothing to
keep exits 0 after binding and writes nothing, and a structural failure still exits 1
before any line. The warden's own death leaves the compositor unsupervised;
nothing restarts the warden. The readiness wait is libdriver's
`READY_WAIT_MS` (10 s) in `READY_POLL_MS` polls, the figure the keeper's
horizon, which clients wait out, is built on.

**A driver starts no process** ([[inv-i34]]). The power button's driver, too, does all of its work itself
([[sub-shutdown]], vote M131).

**Standing drivers are kept too, where a new process mends what the old one's death broke**
(`Manifest::is_kept`, [[sub-libdriver-grant]]): those without a name, and those whose manifest
says that their clients open the name again (`clients = reopen`). Each has the same budget and
back-off, on the grant that was computed at its bind. There is one of each: the power button's
driver ([[sub-shutdown]]), since a machine whose button is dead looks like one that works, and
netd ([[sub-netd-server]]), since the mount at `/net` finds the new one by its name
([[sub-kernel-ninep-attach]]). A warden that keeps drivers and no compositor stays as well, and
writes `STAYING` in the place of `READY`, by which init knows that there is no display to wait
for. Behind either word stand the names of those that come back under their own (`READY netd`):
init's first open of `/srv/net` waits for such a one ([[sub-stratum-boot]]). nocturned and virtio-serial are not kept: their clients hold connections of their own.

**One loop keeps them all** (`keep`). Where each stands is a `libdriver::Watch`
([[sub-libdriver-discovery]]): running, in its back-off, started and not ready, or told to end.
While every one runs, the warden sleeps in `t_wait_pid_for(-1)`. Otherwise it listens to the
readiness pipes of those that are starting (`listen`), at most until the nearest time of any and
at most `READY_POLL_MS`; reaps every child that has ended (`reap`, `WNOHANG`); and then starts
what is due, or ends what said nothing for `READY_WAIT_MS`. So a slow start or a long back-off
of one delays neither the reaping nor the restart of another. The bind phase before it is still
one driver after another (`supervise`), as the boot's order depends on it.

## Purpose

One program, spawned by init before the root pivot, that turns a machine's
device list into a set of capability-sandboxed driver processes. It
enumerates what is present, matches each device against a compiled-in
database of driver manifests, works out which slice of the machine each
matched driver may touch, spawns it holding exactly that slice, waits to see
whether it comes up, and restarts it a bounded number of times if it does
not. Then it exits, and the drivers it left running outlive it -- unless it
started something that it stays to keep (the keeper, above).

**It runs in every build shape, not as a probe (#230).** It entered the tree as a
bind-loop proof and was gated inside init's `THYLA_BOOT_PROBES` ladder — but netd
landed a day later and made it the thing that brings up the network, and nothing
revisited the gate, so the lean production image booted with no drivers, no
network and no compositor. A hardware broker is not a test. It now runs
unconditionally, pre-pivot; the test half is a separately-gated slice of its bind
database (Mechanism, below).

It is the only place the two halves of the driver framework meet: one half
says what is out there ([[sub-libdriver-discovery]]), the other says what a
manifest is allowed to have ([[sub-libdriver-grant]]), and this program
intersects them.

## Contract

Its exit code, or its line (`READY`, `STAYING`) when it stays, is
the boot's verdict on hardware, and it distinguishes two
kinds of failure that most systems conflate. **A device that came up wrong is
not the same as a broker that could not do its job.** A driver that crashes
and exhausts its restarts leaves *its own device* unavailable while the rest
of the system is fine, so it does not fail the boot. For optional devices only a structural
failure — a missing binary, an unspawnable child, a driver that cannot be
observed at all — is fatal, and init treats a non-zero exit as a boot
failure. Required storage also fails boot on an unsuccessful probe or early exit.

To the drivers it spawns, its contract is: **you are given a device and told
what you were given, and those two are the same thing.** The authority (the
kernel-enforced allowance) and the information (an argument string describing
the grant) are computed from one value, so they cannot disagree.

To the machine, its contract is a prohibition: **it never reads a device
register.** A bus whose device types are only knowable by asking the hardware
is enumerated by a separate sandboxed process (`/bin/virtio-mmio-source`), not
by the broker itself. Both named binaries are spelled under `/bin`, the path
that names the initrd's programs before the pivot and after it
([[dec-2026-09-25-initrd-bin-directory]]).

## Mechanism

Four phases, in order, and the order is load-bearing in one place.

**Discover.** The static fabric comes from the kernel's device-tree view.
Raw slots of the dynamically-typed bus are pulled *out* of the bind set and
handed to a helper: the broker computes the address window spanning all of
them, spawns a sandboxed process granted only that window, and reads back
typed device records over a pipe. Those records supply identity only — every
resource is rebuilt from the broker's own trusted view, so a compromised
helper can mis-identify a slot but cannot invent an address. The bus fabric
comes from the kernel's mediated topology view and needs no such helper,
because there is no untrusted reporter in that path: the kernel's own
enumeration is the trusted view. Finally one synthetic device is appended
unconditionally, backed by no hardware; the manifest that binds it to exercise
the restart ladder (`crash-probe`) is a fixture since #230, so on a production
boot the device is discovered and simply matches nothing.

**Bind.** Each device gets at most one manifest, the most specific match.
Manifests marked *gather* do not bind per device; their matches are collected
and folded into a single grant at the end, so the trusted seat service gets one process
holding all of its several devices rather than several processes each holding
one.

The bind database is **two sets since #230, and the split is a safety boundary.**
`BUILTIN_MANIFESTS` is the PRODUCTION set — real hardware (the NIC driver,
lictor, netd, nocturned, virtio-serial for the line to the Mac,
[[sub-mac-line]], and the power button), bound in every build shape. `FIXTURE_MANIFESTS` — the 5c
grant/narrowing proof (`menagerie-probe`) and the 5e-2 restart-ladder demo
(`crash-probe`) — is bound ONLY when the caller passes `--with-fixtures` (joey
does, from inside its probe ladder). The split is not cosmetic: `menagerie-probe`
binds `qemu,fw-cfg-mmio`, a node QEMU-virt really provides, so leaving it in the
production set would spawn a test fixture on a shipped boot. The two sets live in
ONE binary rather than behind a cargo feature, deliberately — the production
warden then runs the SAME code the gates exercise, differing only in the length
of its database, where a compile-time split would ship an artifact no gate had
run. Every run logs which database it used (`N manifests (M production, no
fixtures | + fixtures)`), because a boot that silently bound a different device
set than the reader assumes is the whole class of bug this arc closed.

**Grant.** The manifest's declared needs are intersected with the device's
actual resources. This is the step nothing else re-derives — see *Invariants
enforced*. Since H-4b-1 (2026-09-02) a manifest may also name fork-grantable
**capabilities** -- `caps = ["csprng"]` -- which the warden confers at spawn
beside the unconditional `CAP_HW_CREATE` (`cap_bit` maps libdriver's closed
`Cap` vocabulary to the `T_CAP_*` bit; an unknown name never parses, so the
map is total; the grant is `say!`-ed beside the allowance it rides). The
chain stays monotone under I-2: joey confers on the warden exactly the set it
may pass down (`T_CAP_HW_CREATE | T_CAP_CSPRNG_READ | T_CAP_POWER | T_CAP_TCB_DIAL`; it
uses none but the first itself). Two drivers ask: tapestryd for entropy, because its one-shot
placement claims must be unguessable (HALCYON.md 13.7), and power-key for the last two. Before this the
warden's cap grant was a single hard-coded bit, and tapestryd's first claim
mint failed with a silent `E_IO` -- `SYS_GETRANDOM` is gated on
`CAP_CSPRNG_READ`, which no driver held.

**Supervise.** Spawn, wait for the driver to declare itself, and decide.

## Data structures

There are almost none, and that is worth stating: the broker holds a parsed
manifest list, a flat list of discovered devices, a per-manifest instance
counter, a per-manifest gather bucket, and four integer tallies. Everything
else is a local. The grant itself is the library's value type, constructed
per bind and consumed twice.

The manifest database is compiled in as source text and parsed at startup — two
sets since #230, the production `BUILTIN_MANIFESTS` and the opt-in
`FIXTURE_MANIFESTS`, concatenated per run. A malformed built-in is treated as a
build error rather than a runtime condition — the broker fails loudly and
immediately, because a manifest it cannot parse is a driver it would silently
never bind.

## Concurrency

Single-threaded, and the only concurrency is with the children it spawns.
Three places matter.

**Several children that start, wait and die at once.** The keeper's loop never blocks on one
of them: a wait without a limit is taken only while each of them runs or is being ended, when
the next event can be nothing but an exit.

**Reading a helper's output before reaping it.** The bounded read drains the
pipe while the helper still runs, so a helper producing more than a pipe's
worth cannot deadlock against a broker waiting to reap it. The read is capped
so that a runaway or hostile helper cannot exhaust the broker's memory — the
broker is trusted, the helper is not.

**Detecting an exit without reading the pipe.** The broker polls for the
driver's exit separately and uses the pipe only for the readiness data, with
every wait bounded. Blocking on the pipe could not tell it that a driver had
died or stalled: a live service may hold the pipe open for its whole life,
and a driver that neither says READY nor exits would hold a blocking read
forever. A dead
driver's pipe does reach end-of-file, since the kernel closes a process's
descriptors at its exit rather than at its reap, but the broker does not rely
on that.

## Invariants enforced

**This program is [[inv-i34]]'s fourth leg, and it is the one the kernel
cannot check.** Three of the invariant's four guarantees are kernel
properties: a handle stays within its process's allowance, an allowance stays
within what was conferred, and revocation clears everything. The fourth —
that what was conferred corresponds to the device the driver was actually
bound to — is computed *here* and copied faithfully by the kernel.

The kernel's second guarantee looks like it should cover this and does not,
for a specific reason worth stating plainly: it compares a new allowance
against the *conferrer's* own, and this program holds an unnarrowed one, for
which that comparison passes unconditionally. **The check is not merely
silent about the fourth leg; it is vacuous for exactly the process whose
arithmetic the leg depends on.**

What makes the arithmetic trustworthy is not a check but a structure. One
value is computed per bind and both outputs are derived from it — the kernel
allowance and the descriptor handed to the driver — so the authority and the
account of the authority cannot drift apart. Recomputed per restart attempt,
so a restart re-confers cleanly rather than reusing a stale value.

**One further authority is conferred, and only where it is needed.** A driver
that publishes a service into the namespace needs the service-posting bit,
which the broker holds because init granted it — the kernel's per-bit rule
admits a conferrer that is console-attached *or* already holds the bit, which
is what makes the one-hop delegation possible without the broker being
console-attached itself. It is conferred only to manifests that are
persistent and serve a name (`serves_a_name`); a driver the broker intends to tear down, and one
that says it serves none, get nothing.

## Error paths

**A helper failure is non-fatal.** If the sandboxed bus enumerator cannot be
spawned, emits malformed records, emits non-text, or reports a device outside
its own domain, the broker logs it and binds whatever else it found. The
out-of-domain rejection is where the discovery containment is actually
applied: a reported device whose address is not one of the broker's own
trusted slots finds no match and is dropped.

**A readiness timeout is treated as a crash, not as a failure.** A driver
that neither signals nor exits within the bound is killed and fed to the
restart policy, because a hang may be transient. A driver whose first output
line is anything other than the readiness token is treated the same way.

**A driver that cannot be observed at all is structural**, killed and
reported as a hard failure that fails the boot — on the reasoning that a
blind wait on a long-lived driver would hang the broker forever.

**Two outcomes fall outside the tally.** If the grant cannot be computed —
the device's resource count exceeds what an allowance can hold — the bind is
logged and skipped, and none of the four counters move. See *Caveats*.

## Performance

Not a factor. The whole program runs once, before the pivot, over a few dozen
devices, and its dominant cost is waiting: a readiness poll at a fixed
cadence up to a ten-second give-up, and an exponential back-off between
restart attempts. On the reference machine the entire bind phase — five
binds, one of them restarted three times — completes well inside the boot.

The one deliberate cost is the restart ladder: a driver that always fails
burns its full back-off sequence before the broker gives up on it. That is
the intended trade, since the alternative is treating a transient failure as
permanent.

## Prosecution

- **The grant arithmetic**, because nothing re-derives it. The intersection
  must not produce a window, interrupt or bus function the bound device does
  not have. This is the whole of the fourth leg.
- **The single-value discipline**, since it is what keeps authority and
  description honest. Any future path that computes one of them separately
  reintroduces the drift the structure exists to prevent.
- **The gather fold**, because it is the one path that grows a grant beyond a
  single device. The library re-checks that every folded device matches the
  manifest, rather than trusting the caller's own matching — a good
  discipline, and the fold is still where an over-grant would be easiest to
  introduce.
- **The helper's window**, because it is the least-trusted recipient of any
  grant the broker makes.
- **The never-reads-a-register rule**, which is what keeps the
  hardware-poking outside the trusted computing base. A future bus that
  tempts the broker to peek would move that boundary.
- **The soft/hard split**, since it decides whether a hardware problem stops
  the machine. Widening *hard* makes the boot brittle; widening *soft* lets a
  real failure through.

## Seams

- **The manifest database is compiled in.** The design calls for reading
  manifest files from the filesystem; that is a v1.x step and the shape is
  already right, since the database is just a parsed list.
- **Only two bus kinds are enumerated.** Others named by the design are
  unbuilt.
- **Device-removal notification does not yet reach a driver's consumer.** The
  broker can revoke and terminate; propagating that outward is a later step.

## Caveats

**The declared framework-ABI field is never compared, here or anywhere.**
Every manifest declares which framework version it targets, the constant it
should be compared against is defined and exported, and both the design
document and the library's own documentation state that the broker refuses a
manifest whose version it does not implement. No code performs that
comparison. The field is parsed, stored, printed back out when a manifest is
re-encoded, and asserted on in one test — and read by nothing. Today every
manifest is compiled in, so the value is whatever this build wrote; the
moment manifests are read from files, a stale third-party driver binds
silently instead of being refused. Tracked with the library-side finding.

**The audit line under-reports a gathered grant, and the audit line is the
only external check there is.** Every bind is logged with its granted
resources, and for three of the four axes the log prints a *count*, which
survives folding correctly. The fourth prints a scalar — the primary bus
function — and drops the rest. On the reference machine the compositor is
granted four bus functions and the line names one; the only hint that
anything was folded is that its interrupt count is four. The grant itself is
right in both directions: the kernel receives all four, and the driver is
told about all four. What is wrong is the record. That matters more here than
it would elsewhere, because this is a computation nothing re-derives, so a
human reading the boot log is the entire audit — and the one axis the log
reports dishonestly is the one that folding actually multiplies.

**Two of the five terminal outcomes for a matched device are absent from the
summary.** The final line reports how many devices were bound and how each
ended, and invites the reading that bound equals the sum of the rest. A
device that matched a manifest but whose grant could not be computed is
counted in none of them — not even as a failure — so a machine where a
driver silently never started prints an unchanged, entirely green summary.
Not reachable on the reference machine, where no device has enough resources
to overflow a grant; reachable by configuration, since attaching enough
matching devices to a gathered manifest overflows the fold and would leave
the compositor unstarted with nothing in the summary to say so.

**The helper's window is a hull, and its safety argument is about capacity
rather than containment.** The broker grants the bus enumerator a single
window spanning every slot, because the slots outnumber the windows an
allowance can hold — that reasoning is sound and stated. What is not stated
is that the span is a convex hull: anything lying *between* two slots would
fall inside the granted window. On the reference machine the slots are exactly
contiguous and the hull is exact, which is why this is recorded here rather
than filed. A board that interleaves them would want the cheap check the
broker does not make — that no other discovered device's window intersects the
hull.

**A readiness contract has a second consequence it does not state.** Drivers
are told their first output line must be the readiness token and everything
else must go to the console, with the stated reason that a stray log line
would be misread as readiness. True, but that reason only covers output
*before* readiness. After it, the broker closes its read end and walks away,
so a persistent driver writing a second line is writing into a pipe with no
reader. Every driver today honours the contract — the network daemon signals
readiness last and says nothing after — so this has never bitten; a future
chatty driver would find the consequence unstated.

**One failure classification has two producers and a comment for one.** The
unobservable-driver case is documented as unreachable because every driver is
spawned with a pipe — true of one way into that state, but the exit poll
failing produces it too, and that path ends in a hard failure that fails the
boot.

## Provenance
(generated -- incoming `touched` backlinks, newest first; never hand-written)

## Proposed PCI interrupt grants

The function-bound interrupt design in `docs/PCI-INTERRUPTS-DESIGN.md` retains
BDF-scoped PCI allowances and derives endpoint routing inside the kernel. Raw
PCI INTID grants cease to be endpoint authority under that proposal. Current
grant behavior is unchanged; see [[dec-2026-09-17-pci-interrupt-domains]].

## PCI interrupt authority (2026-09-17)

PCI manifests for Tapestry, netd and Nocturne now request no raw IRQ allowance.
Their existing BDF allowance authorizes function-bound endpoint creation. DTB
wired drivers retain their IRQ allowance axis. This removes device-order-based
line ownership without granting drivers a controller INTID or message address.

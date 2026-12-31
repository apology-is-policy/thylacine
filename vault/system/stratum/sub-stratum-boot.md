---
id: sub-stratum-boot
type: sub
parent: moc-stratum
title: "Bringup — spawn, wait for an event, attach, pivot"
code:
  - usr/joey/joey.c
  - tools/test-joey-owner.py
  - tools/host-tests/joey-owner.c
  - tools/test-joey-sessions.py
  - tools/host-tests/joey-sessions.c
  - tools/test-joey-disks.py
  - tools/host-tests/joey-disks.c
  - tools/test-joey-sysdisk.py
  - tools/host-tests/joey-sysdisk.c
  - tools/test-joey-warden.py
  - tools/host-tests/joey-warden.c
  - tools/test-joey-reaped.py
  - tools/host-tests/joey-reaped.c
audit: hard
guarded-by: [inv-i28, inv-i45]
validated-by: [prose, gate-smp, gate-interactive]
locks: []
abis: []
design: ["docs/reference/86-pouch-stratumd-boot.md (the 16c design section)"]
created: 2026-08-02
updated: 2026-12-31
---
## Session factory handoff

Kernel bootstrap stamps Joey with the explicit session-registry factory role.
Userspace Joey delegates it only to login, whose first namespace operation
creates the private resident-service view. CI boot probes exercise three
users, same-principal overlap and twenty distinct login/logout cycles.
While michael, cora, susan and michael again are logged in at once,
`sessions_beside_each_other` looks at their memory (SHARED-MEMORY-ACCOUNTING
20) through `capacity-probe session`, typed into each shell: four accounts,
none of them the root's or the cache's. cora's session then holds 64 MiB and
sets 64 aside, michael's first 32 and 32, by `capacity-probe hold`. Each amount
has to be on the account of the session that took it and on no other, and to be
missing from the machine. cora logs out with the program still holding, which
the end of the session ends: the machine has to have that back, and michael's
account to be as it was. A dead program's memory goes when its parent waits for
it, so joey sweeps its orphans before each look, as `wait_session` does at
once in service (S29-526). Boot-fatal (`joey: sessions beside each other FAILED:`
and what). A session at rest may move by 8 MiB meanwhile and the machine by 32,
since the file cache is in the same pool; neither figure is measured yet. The
look runs over mocked logins in `tools/test-joey-sessions.py`, a broken world
for each message. A pipe login's programs get an input that has ended, as the
console's do, which is why `hold` waits for no line and is run with `&`. The
extra THYLA_D7_HOLD_LOGINS fixture is default-OFF and exists solely to hold
two pipe-fed logins during a third interactive Haul session; normal production
builds do not retain fixture users.

## Purpose

Take the machine from a read-only initrd to a disk-backed root. joey spawns
`stratumd` with the capabilities it needs, waits for it to be genuinely
ready, wraps its byte-mode service in the kernel 9P client, and swaps the
process root onto the result — carrying forward every mount the old root
held.

## Contract

**`LOGIN_CAPS` gains `CAP_TCB_DIAL` (U, 2026-09-23).** joey dials
`/srv/stratum-fs` itself for the boot readiness handshake and holds the bit via
`CAP_ALL`. `/sbin/login` needs it for two reasons: it dials byte-mode
`/srv/stratum-ctl` for the per-user DEK lifecycle, and it must HOLD the bit to
confer it on the per-user home proxy it spawns ([[sub-stratum-session]]) -- a
capability can only ever be narrowed on the way down (I-2), so an intermediary
that lacks it cannot pass it on. It is deliberately absent from the shell's
`SHELL_CAPS`. See [[sub-kernel-devsrv]] for the gate this feeds.

The coordinator itself is still spawned with neither `--user-policy` nor
`--datasets-allowed`, so it admits every Tattach that reaches its socket. That
is now defence-in-depth rather than the boundary, and it is NOT a quick fix: the
policy is a static argv list baked at boot, while users are minted at runtime by
corvus from `FIRST_AUTO_ID` 1000, so at coordinator start there is no user to
enumerate. Queued, not done.


**Imperium boot fixtures (2026-09-17).** The integration adds the
imperium capability/authorization probes to joey's test ladder and initializes
the fixture imperium key for the eligible test identity. Production
self-elevation still requires a corvus eligibility record and a trusted SAK
episode; the tool does not bypass that path. Haul's posting gate is exercised
by a separate interactive test against a real npxf server.

**B-1a probes in the ladder (2026-09-23).** joey spawns `/protect-probe` and
reaps it by pid with `t_wait_pid_for`, requiring status 0 -- eight legs of the
permission ceiling driven from EL0 through `SYS_BURROW_RESERVE` /
`SYS_BURROW_PROTECT`: reserve-raise-write, RELRO, grow / shrink / grow keeping
contents, seal, X refused before the lookup, the malformed-word refusals, a
2 MiB-aligned reserve, piece detach. Then
`pouch_smoke_one_expect_fault("protect-guard-child", "protect-guard-child:
touching the guard")` -- the expect-fault census, which requires BOTH the
marker in the child's stdout pipe AND a non-zero exit status, so a page sealed
at none that did not guard (the child prints SURVIVED and exits 0) fails the
boot. B-1b adds the Pouch side: `pouch_smoke_one("pouch-hello-mem",
POUCH_CENSUS_MEM)` after the malloc smoke (twelve legs of the exact memory
seam, the mallocng witness among them -- [[sub-pouch-mem]]), and
`pouch_smoke_one_expect_fault("pouch-hello-guard", POUCH_CENSUS_GUARD)` after
the fault smoke (a worker's write into its own guard dies of `snare:segv`);
`/pouch-hello-threads`'s census grew by three legs. gcpark-b (2026-10-12)
matches `/pouch-hello-signals` on `POUCH_CENSUS_SIGNALS` too: its `deaths` leg
(abort, assert, `brk #1` and a NULL store, each read back as the signal it
died of) is what tells the new binary from an old one that also exits 0.
Signal chunk S-3 (2026-10-14) grows that census by `self-faults` (children
that raise or kill themselves with SIGSEGV, SIGBUS, SIGILL and SIGFPE read
each signal) and `errnos` (`kill()` refusals read ESRCH and EPERM, not EIO).
Both rungs are boot-fatal like every other. After the pivot, on the Stratum
root, the file-surface provers run in turn on their census lines:
`/bin/pouch-hello-fopen` (`POUCH_CENSUS_FOPEN`), `/bin/pouch-hello-fd`
(`POUCH_CENSUS_FD`, B-3a and B-3b; since 2026-10-20 it also reads EBADF
for a closed descriptor from fstat, isatty and tcgetattr) and, from B-3f'
(2026-10-20),
`/bin/pouch-hello-links` (`POUCH_CENSUS_LINKS`): legs over the real links
the bake puts at `/lib/pouch-links` ([[sub-substrate-build]]), lstat and
readlink through the native `SYS_LSTAT` and `SYS_READLINK`
([[sub-pouch-fs]]), `hardlink`, where `link` answers EPERM and makes
nothing (0062), and `dtype`, readdir's `d_type` on the fixture and on `/hw`
([[sub-kernel-spoor]]), then, from G12 (2026-10-22), `/bin/pouch-hello-times`
(`POUCH_CENSUS_TIMES`): file times set, kept and read back through every musl
spelling, a link's own times included ([[sub-pouch-fs]]), and then
`/bin/pouch-hello-tz` (`POUCH_CENSUS_TZ`): five
legs over a TZif file the prover writes itself, which musl opens through
`openat`'s translation and maps private (0060), and then, from B-3h4
(2026-11-02), `/bin/pouch-hello-locks` (`POUCH_CENSUS_LOCKS`): the file-lock
prover's eleven legs, every conflict between two Procs or two open files over
Stratum's lock table ([[sub-pouch-fs]]). Each is boot-fatal. The
marker goes out on fd 1
(`t_write`), not `t_putstr`: `SYS_PUTS` is the console, and the census reads
the pipe ([[sub-kernel-protect-witness]]).

**B-1a' rung (2026-09-23).** After the guard child, joey spawns
`/capacity-probe` and reaps it by pid with `t_wait_pid_for`, requiring status
0 -- the EL0 half of ARCH 6.5's capacity contract through the native syscalls,
reading the census joey's own probes read (`/proc/<pid>/status`, the pid from
`t_getpid`; there is no `/proc/self`, the Plan 9 shape; `pages:` is data plus
the pagemap's nodes): a 4 GiB reservation admitted and costing nothing
untouched, the census rising by 8 pages + 13 nodes when touched every 512 MiB,
a protect of the middle GiB releasing nothing, a 2 GiB range detach across the
pieces returning exactly 4 pages + 6 nodes with the survivors' bytes intact,
the rest detached in one range with the census back at its baseline (and an
empty range answering 0), a 512 MiB reservation detaching, an eager region
staying charged until its last piece goes, and the refusals (unaligned, zero
length, below the window) changing nothing. Boot-fatal like every other rung
(`joey: /capacity-probe FAILED`). It runs a second time, as `capacity-probe vouchers`, once the disk is
the root, because a voucher needs a file of a 9P session (`joey: /capacity-probe vouchers FAILED`). Both runs stand inside
`#if THYLA_BOOT_PROBES`, as every start of a test program has to: an image for people has none of them, and a start that
fails ends the boot. `tools/people-image.py --self-test` holds joey to that ([[sub-substrate-build]]). **B-1c rung (2026-09-24).** After it, joey
spawns `/heap-probe` and reaps it by pid, requiring status 0 -- libthyla-rs's
heap as a program sees it ([[sub-thyla-heap]]): 64 MiB of small blocks raise the
data view by at least their pages and by no more than the heap's footprint, and
fall back to within dlmalloc's kept top of the base with no trim asked for and
to the base after one; a 32 MiB block returns every page while a small block
stays live; a reservation switch releases the emptied first reservation; and the
churn is timed on either side of dlmalloc's trim threshold. Boot-fatal
(`joey: /heap-probe FAILED`). **The full-pool rung (2026-11-10).** After the
login E2E, under `THYLA_BOOT_PROBES`, joey spawns `/bin/srvfull-probe` and
requires status 0. Per server (`/srv/corvus` always; `/srv/net` wherever it is
posted, else a `NOT PROBED` line -- and `tools/test.sh` requires netd's OK line
on every boot where netd served `/net`) the probe opens one
connection of its own and starts a holder child with a pipe at its fd 0. The
holder writes a byte when it starts and one per connect that returns; when no
byte has come for 250 ms the probe takes it to be waiting at a full pool and
reads the server's `cpu_ns` from `/proc/<pid>/status` twice, 400 ms apart (one
read call each: the kernel renders these files afresh on every read, so a
paged read stitches two renders). It then closes its own connection, the
holder's waiting connect must be served, and the holder reports the instants
that connect began and returned. The inference is checked against that
report: the attempt is judged only if the connect began before the first
reading, returned after the probe began to free its slot, and returned within
one quiet of it; and only if the holder completed no further connect after the
quiet (one that did had stalled between connects, and nothing was waiting).
An attempt that fails a check is taken again with twice the quiet (three
attempts), and so is one whose waiting connect was served before the quiet had
passed. Two ends are not retaken: a holder whose waiting connect is refused
with no later connect (`REARM`: the server did not serve it once a slot
freed), and a holder that ends any other way. The probe cannot see the pool's
size; "one waiting at a full pool" is a connect that outlasts the quiet and
the window after every earlier one returned inside the quiet, and that the
probe's own free then serves at once. The server's pid comes from the process
set read from `/proc` (libthyla-rs's `procs::list`, whole at any number of
Procs): no Proc of that name, or two, fails the probe. The waiting connect
waits about 650 ms
however long the holder took to start. The bar is a quarter of the window: a server
that keeps asking about a listener it cannot accept from never sleeps and
takes all of it ([[sub-corvus]], [[sub-netd-nic]]). It runs in joey's ladder
because only the system principal or a hostowner reads another Proc's CPU
time. Boot-fatal (`joey: srvfull PROBE FAILED`); it adds about a second per
server to the boot. The CL-5 probe (`probe_cl5_page_budget`)
reads joey's OWN `budget:` from its status file (`proc_status_field`) rather
than restating a constant, asks for one page more (refused: a raise without
authority) and for `0xFFFFFFFF` (refused at validation: over the hard maximum
on any machine short of 16 TiB); since the default IS the hard maximum, the
authority refusal proper -- a narrowed parent asking above itself but below
the maximum -- is the kernel suite's (`resource.spawn_budget_resolve`).

**The spawn cwd tail, through the real ABI (2026-10-06).** `probe_spawn_cwd`
runs after the CL-5 probe, standing joey in `/` and restoring its cwd after. It
sends `SYS_SPAWN_FULL_ARGV` records with the `SPAWN_EXT_CWD` tail at +104 (a
`struct scwd_record` whose offset assert pins the placement) and spawns held,
so each child is read before it runs anything: `/bin/hello` born in `/bin`
reads `/bin` from `/proc/<pid>/cwd`; `hello` under the cwd `/bin` spawns while
the same name with no tail does not (from `/`, after checking there is no
`/hello`); `/nope-cwd` answers -2, a file -20, `cwd_len` 0 -22, `cwd_flags` 1
and an unknown `ext_flags` bit -1; joey's own cwd stays `/`. Each child is
killed through its ctl and reaped. Boot-fatal. Probe83's chdir legs ask the
errno too: `f/..` -20, `nope/..` -2, and `f` named whole -20 (the resolver's own
directory check, not the walk's).

**The thread budget, through the real ABI (thread-model C6, ARCH 7.3.5).**
`probe_thread_budget` runs after the cwd probe. It reads joey's own budget from
its `/proc/<pid>/status` `threadcap:` line, then spawns `/bin/hello` held: with
no tail the child inherits joey's budget; a lone `SPAWN_EXT_THREADS` tail
(`struct sthr_record`, tail at +104) lowers it by one with no authority; both
tails (`struct sboth_record`, threads tail at +120) set budget 3 and cwd
`/bin` together, which pins the kernel reading the threads tail after the cwd
tail; a raise by one, a budget past the hard maximum (0xFFFFFFFF), a zero
budget (-22) and an unknown `threads_flags` bit (-1) are refused -- joey holds
no raise authority, as for the page budget. Each child is killed and reaped.
Boot-fatal.

**The spawn environment tail, through the real ABI (2026-10-28,
[[dec-2026-10-28-spawn-env]]).** `probe_spawn_env` runs after the thread
budget probe. It first sets `PE_JOEY=here` in joey's own `/env`, so the
spawner's environment and the block cannot read alike, and unsets it after.
Each record (`union senv_record`) always writes the environment tail at its
offset, so a leg can clear the bit and leave a poisoned tail in place. It spawns
`/bin/hello` held and reads each child's `/proc/<pid>/environ` before the child
runs:
- the block arrives exactly;
- with the bit clear, the poisoned tail is never read and the child carries
  joey's environment -- at +104, and behind a cwd tail (+120), a thread tail
  (+112) and both (+128), the cwd still landing;
- an empty block gives an empty environment;
- a repeated name arrives once, with the later value;
- the tail is read at +120 after a cwd tail, +112 after a thread tail and +128
  after both, and the cwd still lands.
Refused, with no child: a record with no `=` (-22), a `/` in a name (-22), the
name `..` (-22), an unterminated block (-22), a value past 4096 bytes (-7), a length past 32768
(-7), a NULL pointer with a length (-14), a nonzero `env_flags` (-1) and the
next unknown `ext_flags` bit (-1). joey's own environment is checked unchanged.
Boot-fatal. Both probes derive the next unknown bit from libt's
`T_SPAWN_EXT_FLAGS_ALL`, which the mirror check holds to the kernel's, so a new
tail cannot turn an "unknown bit" leg into a garbage-tail read.

**go-threads, the budget against Go's M model.** Inside the go-goroutines
success branch, `go_threads_run` spawns `/bin/go-threads` (300 goroutines,
each locked to its own M at once) as principal 1000, so the budget applies
(joey is exempt), its output on a pipe drained to EOF before `reap_bounded`.
Under the inherited default budget it must exit 0 with no refused create;
under a 256 budget set by the tail it must die with the Go runtime's
"failed to create new OS thread" -- the control that the first run reached
past 256. Either failing returns joey 1. Absent only if the Go fork was absent
at build, like go-goroutines.

**The readiness wire, read directly (#98 NP-3b, 2026-09-28).** Before its
net-6b polls, joey reads the udp connection's `ready` file with `t_pread`, and
pty-probe (the PTY-2e rung) does the same to `/dev/pts/<n>ready` before the
slave opens. Each requires -22 for an offset bit above the mask other than the
snapshot bit, POLLOUT from a POLLOUT snapshot, 0 at once from a POLLIN
snapshot of an idle file, and a 1-byte read cut to 1 byte (NET-DESIGN 12.2,
[[sub-netd-server]], [[sub-ptyfs]]). The refusal is checked first because a
server that ignored the high bits would answer it at once, a clean failure,
where it would hold the POLLIN snapshot and hang the boot. Boot-fatal; each was
seen to extinct the boot with its server's pre-change file.


Ordered, and every step is boot-fatal:

1. **Spawn** `stratumd` with `CAP_HW_CREATE | CAP_CSPRNG_READ` and
   `SPAWN_PERM_MAY_POST_SERVICE`, argv naming the pool, the keyfile, the
   FS and `/ctl` listen paths, the corvus socket, and the SYSTEM uid.
2. **Wait for readiness** — block on stratumd's stdout pipe until the
   token `bound and ready` appears, or EOF.
3. **Open** `/srv/stratum-fs` (open-is-connect through the namespace),
   yielding a client byte-conn Spoor.
4. **`SYS_ATTACH_9P_SRV`** wraps it in the kernel 9P client → a `KOBJ_SPOOR`
   for the FS root. Close the now-redundant conn fd.
5. **Pre-pivot probe** — walk + read `/thylacine-version` through the
   attach handle, proving Twalk + Tlopen + Tread end to end.
6. **Grab O_PATH handles** to everything the old root carries.
7. **`SYS_PIVOT_ROOT`** — atomic root swap.
8. **Re-graft** each saved handle onto the new root by `mkdir` + `MREPL`.
9. **Post-pivot probe** — read the sentinel again, from the new root.

## Mechanism

**Readiness is an EVENT, never a duration. This is the dossier's central
fact.** The original code polled `/srv` on a fixed retry budget — which was
really a *guess* at how long a crypto-heavy mount takes. Fast enough under
HVF; under TCG the guess raced a **healthy** stratumd and declared the boot
fatal mid-mount. A boot must be deterministic and oblivious to host speed
("M-series HVF or a potato"), so joey blocks on the pipe until stratumd
emits its token.

The token choice is the sharp part. stratumd prints a `serving …` line
early — and that line is **optimistic**: emitted *before* the mount and the
bind. Keying on it would reproduce the original bug with extra steps. The
truthful signal is `bound and ready`, printed only once every fallible step
has succeeded — FS mounted, socket bound and posted, `/ctl` up, workers
spawned — immediately before `accept()`. This is
[[haz-harness-fail-open]]'s rule stated positively: *verify the artifact,
not the intent.* The optimistic line reports intent.

EOF on that pipe is the other terminal outcome, and it is unambiguous
because joey dropped its own write reference first: EOF means stratumd's
last writer closed, i.e. it died before signalling. The blocking read also
drains the pipe, so stratumd can never stall on a full buffer while joey
waits for it. The scan carries `rtlen-1` bytes across read boundaries so
the token is found even when it straddles two chunks. The harness's 180 s
boot timeout is the only outer backstop — for a stratumd that hangs *alive*
without signalling, which is a stratumd bug and not a host-speed race.

**After readiness, two threads own the pipe for the daemon's lifetime.**
joey stops reading at handoff. Without a standing reader, a full pipe
blocks a stratumd thread mid-write — and under the FS that wedges the
**whole system**, proven live when an instrumented stratumd deadlocked a
boot. Same failure shape as the LS-CI relay's back-pressure bug -- see
[[haz-unread-pipe-wedge]].

One thread cannot both keep reading and print. joey gives up the console
after the boot, so its console writes park for as long as an IM-1 episode
(a SAK's trusted prompt) is open: the freeze of every writer that is not
console-attached is the anti-spoof property. Until 2026-11-15 one drainer
did both, and an episode parked it mid-forward: measured with a probe
stratumd and a held 20 s episode, nothing was read, and stratumd's writing
thread sat blocked for 15 s once 4 KiB was waiting (operator vote 131 chose
the split). Now the **reader** never touches the console: it copies the
pipe into a 16 KiB ring (`struct sd_drain`). The **printer** writes the ring
to the console, and an episode parks it and nothing else; a short count is
written again, never skipped. A write that took nothing goes again after
10 ms, the wait doubling to a second while nothing is taken: each try may
hold the console's writer role for the #67 deadline, and every other writer
queues behind it. A full ring drops what does not fit and counts it -- with
no episode too, when a burst outruns the console: measured, a 65,600-byte
burst with no episode dropped 49,342 bytes, where the single drainer printed
all of it by slowing stratumd to console speed (247 ms); operator vote 133 kept the
drop, so stratumd is never slowed. The count is printed on a line of its
own -- `joey: N bytes of stratumd output dropped here: the console was not
taking output` -- standing where the bytes were lost: the reader holds 128
bytes back from data for that line and writes it once no bytes have come
for 50 ms (the count is final then), or when room returns; a line written
while the console is frozen may take the reserve, and the next gap's line
then waits for room. Bytes that arrive behind an open gap wait for its
line. A gap still open at EOF is reported by the printer after the rest.

If the reader fails to spawn joey *closes* the read end, so later writes
fail fast with EPIPE: the degraded mode is silenced diagnostics, never an
FS wedge. If only the printer fails, the reader still drains: stratumd never
blocks, and its output stays in the ring or is counted. It reaches the
console only if the boot ends while joey still owns the console: the settle
(below) prints it then.

**The system's files come from a second stratumd, when the initrd says that there is one.**
`/bin/system-disk.version` is that word (`sysdisk_wanted`; `docs/SYSTEM-DISK-DESIGN.md`). joey takes the
slots of both disks from the command line, `thylacine.pool-disk` and `thylacine.system-disk` (`disks_find`), and starts
`stratumd /dev/virtio-blk/<slot> --listen /srv/system-fs --keyfile /bin/system-disk.key --read-only`. When that
disk has been compared with the initrd (below) the pool's stratumd is started, and not before: it writes to its pool
as soon as it has it. Each has a drainer of its own (`struct sd_daemon`). Without the pool's word joey starts
neither: the driver's search for a pool could end at the system's disk and take it from its server.

All of that up to the pool's stratumd is `disks_start`, which `tools/test-joey-disks.py` cuts out and runs with a made-up attach and comparison.
A word that names no place (`3x`, `sd/3`, nothing behind the sign) ends the start on every image: taken for a missing one, it would let the
driver search from the highest slot down and serve what it finds for writing.

**The pool is saved by the clock** (POWER-DESIGN 10, vote 45, 2026-12-28): its stratumd gets `--commit-interval S`. `save_after` takes S from
`thylacine.commit-interval=` on the command line, 5 without that word; a word that is no number up to 86400, or stands there twice, is said and leaves 5; 0 is never,
and joey says that too. The system's disk is read only and gets no such argument. The kernel reads the same word by the same rule
([[sub-kernel-dtb]]), and with 0 holds what it holds until somebody asks; the host test compares the two readers.

**On a card both disks lie behind one program** (`docs/BOARD-STORAGE-DESIGN.md`), and the words are
`thylacine.system-disk=card/2 thylacine.pool-disk=card/3`: these two places and no others, both words, in an image that has the system's
disk. Anything else ends the start with a sentence, a word like `card/x` too, which is never taken for a missing one.
`bootarg_after` finds only whole words, between the same blanks as the Warden's, which reads the line too and starts the card's server; a disk
that is named twice ends the start (`BOOTARG_TWICE`), two slots as well. A name that does not end in `=`, a lever of the probes
(`bootarg_has`), is a word of its own or it is not there; twice is there.
`card_open` connects to `/srv/card` once, opens `2` for reading alone and `3` for both, and drops the connection. `sd_start` then
gives a stratumd its one file as descriptor 3 (`--device-fd 3`), without `CAP_HW_CREATE`, and closes joey's own. The mount of the card is
not LOOSE, and its server keeps the kernel from caching it. `tools/test-joey-disks.py` runs these functions over a made-up card server and a
made-up spawn: what is said, and what each stratumd is born with. In a guest it ran first on 2026-12-28, on QEMU's Raspberry Pi: both stratumds
came up from the card, and the ladder ran with its root there.

**Who hears that the card is gone** (`docs/BOARD-CARD-LOSS.md`, votes 48 and 49). Where the image has a system's disk and the two words are `card/2` and
`card/3` (`disks_on_card`), `warden_start` makes one pipe more, gives the Warden its reader as descriptor 3 and its writer as 4 with the word
`card-notice=3,4`, and closes joey's writer behind the spawn: held here, the end would never come. Behind the boot, with the console open, `card_notice_start` starts, once the console's renderer listens, since it says its sentence only once,
`/bin/card-notice` (by its path: behind the pivot joey stands in `/`, and the initial RAM image is the first at `/bin`, so no page of it has to come from a disk that is gone) with that reader, and with a copy of the console that can only be written (`t_dup`), for what is typed is not for it. When it does not start, a line says so and the machine goes on. A loss before
that is joey's own failed boot. `tools/test-joey-disks.py` runs both functions too, in both shapes of the build. On QEMU's Raspberry Pi 4 (2026-12-29) the program was there from the login to the shutdown and said nothing, and with the card's server killed the sentence stood on the console 0.2 s later, once.

**A machine without a network device** has no netd, no `/net`, and goes on. Of the ladder's rungs the ones that need `/net` stand inside its mount;
`/go-net` stands behind it and is fatal, so such a machine did not start. It is left out now where warden's ready line names no netd
(`netd_kept`), under a state of its own, `net=NO-NETD`: there is no such device, or its driver never came up, and joey cannot tell which. Where netd
was there and is gone, the rung runs and ends the start, as before. The container of the git-https rung, where it is baked, is granted `/net` and stays out with it. The V-1b container's place takes its twin,
`/vivarium/pheno-offline`: no grant, and the same probe as `linux-offline`, which leaves out the legs that need a socket and wants `socket()` to
fail (L377). A guest with a network runs the twin in `viv-run.exp` alone, from a copy in the user's home: in the pool its report file is SYSTEM's and 0644. The suite's guest has a device, so `tools/check-arc-gates.sh` fails on that
state and names the reason (its cases GS), and `tools/test.sh` and every wait of the scenarios (`lc_never`) fail on joey's line `/srv/net absent`, which every build
shape prints.

What goes where is found out on the two bare trees, before the pivot and before the first mount: a walk
through the namespace would cross into what is mounted by then. `sysdisk_plan` starts from the system's top
directories, and `sysdisk_top` says what becomes of each. `/lib`, `/etc`, `/manual` and `/deck` are unions, the pool's
own first, which takes the creates (operator votes M151 and M158: a host owner's file goes in front of the
system's). Any other (`/goroot`) is mounted whole; one that has something in it in the pool is a union as well. What
the pool has none of gets a place there. A union has one level, so the pool's `/lib/halcyon` would hide all of the
system's: what both have below is looked at in the same way. Below `/lib` and `/etc` (`SYSDISK_EACH`) the walk goes
by the system's names and makes in the pool what it has none of; elsewhere it goes by the pool's, so that work is
bounded by the directories that the host owner made. There is room for 47 below the top, 8 deep, with paths of 160
bytes; the system's own are about a dozen (`shared()` in `tools/test-joey-sysdisk.py` counts them from
`tools/people-image.list` and allows 32). A directory for which there is no mount left is not made, since an empty one
without a union would hide the system's (`sysdisk_room`); neither is one that the pool cannot take, and the system's is
seen there with a line that no file can go in front of it (`sysdisk_alone`). What the pool has and is over the 47 or the 160, cannot be opened, or is no directory where the system has one stays in
front of the system's, which is not seen there (`sysdisk_left`). A directory 8 deep, one that does not say what is in it and
one that joey may look for no name in are a union all the same, and a directory in them hides the system's of that name
(`sysdisk_below`). Each has one line, and the start goes on, since nobody could mend it from inside. A directory of the
system's that cannot be read ends the start. `tools/test-joey-sysdisk.py` runs the plan over two trees in memory, and refuses each mount once. After
the pivot `sysdisk_bind` mounts them (at a union two mounts, `sysdisk_mine`'s of the pool's own directory on itself with `MREPL|MCREATE`, then the system's `MAFTER`), parents first, and the initrd's `lib/` goes in front of `/lib` then.

The mount is LOOSE, which is right for a disk that takes no writes. Its first check is the text of
`/thylacine-version` on it against the initrd's: both have a number that was drawn for the bake. The pool's has a line
more (`pool_says`), so the pool in that disk's place, with that disk's key, is refused by a line of its own, before
the pool's server is started. Before either server joey holds the two keys against each other (`disk_keys_check`) and
wipes what it read: with one key for both, a copy of the system's disk could stand in the pool's place. A step that
fails for the system's own disk ends the start with one line, `joey: the system's disk: <what> FAILED`.

**A pool with nothing in it is filled at the first start** (`pool_fill`, `docs/SYSTEM-DISK-DESIGN.md` 7.2). An image for people has
such a pool, and the Mac app makes one for each person ([[sub-mac-app-machine]]). joey does it between the two attaches and the plan above, on the bare
tree, and only where there is a disk with the system's files: `/tmp`, `/lib/aurora`, `/thylacine-version` with the text of that disk and the pool's line, and
`/var/lib/corvus/unfounded`, by which the first start asks for an owner. `/being-made` is made before all of it and taken away
last, and a pool that has it is filled again: Stratum commits the whole pool up to one moment, so a cut leaves a pool that is empty, one with that
name, or a whole one. The mark goes only into a directory of corvus's that has nothing else in it. A pool whose top cannot be read is taken for no new
one, with a line. A step that fails ends the start, `joey: the new pool: <what> FAILED`. `tools/test-joey-sysdisk.py` cuts the power
before each step and refuses each one.

**A boot selftest proves the split without stratumd or an episode**
(`sd_drain_selftest`, BOOT_PROBES, boot-fatal). A sink that parks until
thawed stands in for the frozen console and takes at most 100 bytes a call
(40 in legs 2 and 4, less than a gap line, so the line goes in pieces), as an
episode's boundary cuts a write short. Four legs, each through a pipe of
joey's own; in every leg the pipe's writer must never be held up, frozen
sink or not:

1. Frozen while 64 KiB arrive, then the bytes stop: the reader's line must
   come after the quiet spell. That line takes the reserve and ends the ring
   on a newline, so one extra line, still frozen, joins a gap behind it (one
   it opens, or one a quiet close mid-burst left open) and puts nothing in
   the ring; that gap's line (the reader's after the thaw, or the printer's
   at EOF) must not start with a newline. The settle must not call the frozen
   ring caught up, both before the extra line, with no gap open (so only the
   ring's unprinted bytes can say no; skipped, and the PASS line says so, when
   a quiet close mid-burst left a gap open), and after it, with its gap open.
2. Frozen with no quiet timer: thawed, the ring is printed with the gap still
   open, and the settle must not call that caught up; frozen again at EOF,
   with the gap's line not yet printed, it must not either. Exactly one line,
   the printer's.
3. 40 KiB through a running console (the ring wraps), then frozen while
   32 KiB arrive, then thawed while 96 KiB more arrive at a line a
   millisecond. There is no quiet timer, so only bytes arriving behind the
   gap close it, and the sink takes nothing on every 25th call. The writer
   moves from the paced phase to the frozen one only once the printer's
   index has passed the last paced byte, and writes the first thawed line
   only once the printer has freed room for the gap's line, that line and
   the reserve, so the frozen phase's gap (16,512) and where its line stands
   are exact.
4. No printer: the settle prints the ring while the reader still runs and
   must not call the open gap caught up. Two lines put in the ring close that
   gap; with no gap open, the pipe quiet and a console that takes nothing, it
   must not call the ring caught up (only the unprinted bytes can say no,
   whatever the timing). Then stratumd writes all the time the settle prints:
   the sink writes the stream's next line each time it is called, so until the
   settle's budget is spent a line is always in the pipe, being read, in the
   ring or counted in a gap, whatever the threads' timing; the settle must not
   call that caught up and must print no more than a ring's worth and one
   write. Then
   80 lines arrive with nothing printing them, more than the ring holds: the
   settle prints the ring and must not call the open gap caught up. At EOF,
   with a console that takes nothing, it must not call the drain caught up
   and must still end; then it prints the gap's line.

What each sink took is read back against the stream: runs of the stream's
bytes, each starting exactly where the bytes before it and the losses counted
between them end, and gap lines whose counts are above 0 and which start
with a newline exactly when the byte before is not one. Legs 1 and 2 must
keep exactly the first 16,256 bytes (the ring less the reserve), as must
leg 4, and leg 3's
first line must stand at stream offset 57,216 (its 40 KiB plus 16,256)
and count exactly 16,512.

The selftest runs while joey still owns the console, so it cannot see a
reader that writes to the real console. **The build checks that instead**:
`tools/check-drain-reader.py` disassembles the built joey, follows every
direct call and branch from `sd_reader_main` by its target address (never a
symbol name: two static functions may share one), and fails unless each
system call it reaches is poll, read, a futex wake, thread exit or exit (by
name, the numbers from the kernel's enum). A function whose last
instruction can fall through (anything but an unconditional branch, a
return, a trap, an exit call, or a call to a function that never returns)
runs on into the next, which is followed too. It fails closed on an indirect
call, branch or return, a branch or a fall-through to an address that starts
no function, a branch form past the ARMv8.0 floor, or a call number that is
not a constant (a move from the zero register is 0) in the straight run of
instructions before its `svc`. Its self-test runs first, and
`tools/build.sh` stops on either failing.

**joey's exit waits for the drainer to catch up.** Every return of joey's
`main` ends the boot, and joey's exit ends both drainer threads with it, so what
stratumd wrote last -- why it refused the boot attach, say -- never reached the
console: on 2026-11-12 a failed attach extincted with no cause, and finding it
meant reading three trees. `main` now wraps `joey_main`. Once the drainer is up,
`sd_drain_settle` parks 10 ms at a time until three parks in a row find the
pipe empty (a zero-timeout poll, which takes nothing from the reader), every
chunk the reader has woken for also handled, the ring printed with no gap
open (after the end of the pipe, the last gap's line printed too), and the
count handled unmoved; or until the printer has printed everything after the
end of the pipe. The reader waits in a poll and counts a chunk as woken
before the read that takes its bytes out of the pipe, so a chunk is always
in one place the settle looks: still in the pipe, woken and not yet handled,
in the ring not yet printed, or counted in an open gap. With no printer, the
settle is the ring's consumer and prints what it holds, up to the head it
sees at each park and at most a ring's worth (16 KiB) and one write in all,
then the last gap's line; it can, because joey returns only before it gives the console up,
so no episode can park it. It gives up after 100 parks, so a daemon that
keeps writing, or a console an episode holds, holds the end of the boot for
about a second, and with no printer for at most the console time of the
16 KiB and one write more.

**The attach opts into loose cache mode, and the premise is written down.**
`T_ATTACH_9P_LOOSE` on the SYSTEM mount asserts: this pool's block device
is exclusively guest-owned, concurrent sessions reach disjoint datasets,
own-writes invalidate through this same client's Larder, and corvus's
private tree has no system-mount byte reader. Those are the conditions
under which [[inv-i38]]'s close-to-open guarantees still hold with
revalidation relaxed. Any of them ceasing to be true revokes the flag here.

**Neither of joey's attaches is caped.** The identity cape (IDENTITY-DESIGN
3.2) makes the mounting principal the owner of every file, for a server whose
ids mean nothing in the guest. Stratum's owners are guest principals, and the
kernel's DAC must see them, so the SYSTEM mount passes no `T_ATTACH_9P_CAPE`.
The viv-channel boot witness attaches its own diorama over a pipe pair with
flags 0 for the same reason.

**Not every served tree should be mounted, and the discriminator is where its
authority lives.** This is the newest rule in the sequence and it arrived as a
P1, so it is worth stating before the carry list rather than after.

The compositor daemon posts two services, and joey leaves neither mounted:

| service | mounted at boot | why |
|---|---|---|
| the compositor tree | **only for joey's check**, at `/dev/tapestry`, then unmounted | a mount is one of the compositor's eight connections and names the compositor of its day, so each login makes its own ([[sub-newns]], votes M104 and M105) |
| the GPU seam | **no** — posted only | its authority is *per-connection* |

joey's check (`joey_tapestry_check`) opens the compositor's service, mounts it,
reads `ctl` in a probes build and unmounts it. While warden is resident it keeps a
compositor, which may be between two incarnations at that moment or die under the
check, so the check is made again every 200 ms for up to 10 s. A failed tree counts
against the compositor only if its root still answers a stat; one that does not is a
compositor that died under the check, which is an absence. A tree that still
fails at the end therefore belongs to a living compositor and is fatal. If nothing
answers, joey says so and starts the console renderer all the same, since the renderer
waits for the keeper's horizon itself ([[sub-aurora]]). An absent service with no resident
warden is a machine with no display, and the renderer is skipped. Witnesses:
`ls-gpu-sever-boot`, whose lever has joey sever the compositor just before the
check, and `ls-gpu-sever-away`, whose lever (`thylacine.test-boot-away`, a probes build
only) has joey sever it and make no check, so that the renderer always starts with no
compositor there. Resident is a warden that said `READY`; one that said `STAYING` keeps
drivers and no display ([[sub-warden]]).

**The first open of `/srv/net` waits for a netd that warden starts again** (`joey_open_net`). The
mount at `/net` finds a new netd by itself ([[sub-kernel-ninep-attach]]), but it has to be made
once. Where the line of warden names netd (`joey_read_ready_line`), joey tries that open for 15 s;
where it does not, once, and a machine without a network card loses no time. Both functions run
over a mocked pipe, name and clock in `tools/test-joey-warden.py`; `net-again-boot`, whose lever
(`thylacine.test-net-away`, a probes build only) has joey kill netd just before, shows it in a
guest.

The GPU seam's entire authority model keys on the connection: the owning
connection gates every context and buffer resolve, and one context per
connection *is* the [[inv-i45]] exposure bound. **A shared mount is one
server-side connection.** So mounting it once for everyone aliased every process
on the box onto joey's single connection — one process could submit an arbitrary
command stream into another's rendering context, read its buffers back, or
destroy them, and no second process could ever obtain a context at all. The
audit rated it P1 and the fix was to stop mounting: clients open the service
directly or mount it into their *own* namespace, which is what makes the
design's "per-process by construction" claim actually true.

Two details of the corrected shape matter here. The boot probe now reads the
seam's control file **over the connection it just opened**, by walking the
returned descriptor rather than a namespace path — introspection only, no
context minted, so the aliasing hazard never arises even transiently. And joey
holds no standing connection to the seam afterwards, because a second listener
sharing the daemon's connection pool had already starved the compositor's own
listener once (eight opens against an eight-slot pool), which is now bounded by
a per-root budget.

The unmount comes before the first program joey starts after the check, because a child copies
the namespace and would keep the mount's connection. Until 2026-12-21 the mount stayed, every
login inherited it, and after a compositor restart it named the dead one everywhere.

So the init program's mount question is not "carry it or lose it" but **"should
this tree be global at all?"** — and the answer is no whenever the served tree's
authority is per-connection.

**The pivot is a swap, so everything else must be carried by hand.** Nine
O_PATH handles (eight on an image built without the LLVM fork, which ships no
`lib/`) are taken *before* the swap and re-grafted after: `/srv`,
the initrd's `bin/` (→ `/bin`) and `lib/` (→ `/lib`, before the disk's own:
[[dec-2026-09-24-union-covered-directory]]), `/proc`, `/ctl`, `/dev`, `/hw`,
`/hw/pci`, `/env`. `/hw/pci` (2026-09-21) replaces an accident.
`/hw/pci` is mounted INSIDE the devhw tree, on its synthetic `pci` child;
it used to work post-pivot only because the orphaned boot-generation entry
was keyed on that child, which the `/hw` re-graft made reachable again.
The pivot now SHEDS the boot generation ([[sub-kernel-territory]]), so the
re-graft is explicit — and the aliases the old devramfs root used to carry
into `/bin` (`/bin/proc`, `/bin/srv`, `/bin/dev/cons`) are gone with it.
Since B-1d the bind's source is the initrd's `bin/`, not its root
([[dec-2026-09-25-initrd-bin-directory]]), so `/bin` lists programs only —
never the mount points or `lib/`.
For the seven device trees, O_PATH crosses the mount and yields the *Dev
root*, not the synthetic mount point — that distinction is what makes the
re-graft land the real tree; `bin/` and `lib/` are plain directories of the
initrd, and no mount is crossed. Each re-graft onto the DISK root is
`mkdir`-then-`MREPL`, except `/lib`, which is `mkdir`-then-`MBEFORE` so the
disk's own `/lib` stays in the union (`/hw/pci` has no `mkdir`: its point is
devhw's synthetic `pci` child), and the
`mkdir` must be idempotent because the pool persists across reboots and a later boot finds
its own directories already there.

**joey works in `/bin` until the pivot, and in `/` after it.** Its first act
is `t_chdir("/bin")`, fatal on failure (the kernel starts the boot namespace
there too, and joey does not lean on it): every bare program name joey spawns
before the pivot, and every one its children spawn, resolves through the
working directory, and the programs live in the initrd's `bin/`. The working
directory is a name (LS-4), so the same `/bin` means the initrd's `bin/` before
the pivot and the bound `/bin` after it. Right after the pivot joey sets it back
to `/`, so the services and sessions it starts from then on inherit the disk
root; its post-pivot spawns name `/bin/<prog>`, which also resolves before the
pivot. A pre-pivot probe therefore sees `/bin` as its working directory (the
`coreutil-smoke` `pwd` leg).

**The `/net` probes are for QEMU's network.** They ask for its addresses and are boot-fatal,
so joey first reads `/net/ipifc/0/status` and leaves them out, with a line that says so, where
the address is another or there is none (`net_is_qemus`). `tools/test.sh` fails on that line.
One of them writes, as the system, lines to the interface's `ctl` that netd has to refuse:
an unknown verb, and addresses and gateways that no machine can have.

**A tool that a person starts too gets the console as its output.** `console_tool` starts the network, time
and measuring programs of the probe ladder with `/dev/cons` as fd 0, 1 and 2. They print to their descriptors, and
without any their lines would be lost; the boot log has what they say, as before, and so have the gates that read it.

**A lean start provisions, and does not insist.** Without the probe ladder,
`provision_dev_accounts` makes michael and cora on a fresh pool, and a failure there stops the
start, for nobody could log in. On a pool in use the accounts are their owners': when michael
does not log in with the default passphrase, or the system passphrase is not the default one, it
says so, leaves the accounts as they are and goes on. Before, one damaged wrap or one changed
passphrase stopped the machine for everybody. The ladder still insists (OPEN).

**login's `!recover` is driven at the start of a fresh pool (`do_recover_e2e`).** Joey starts login
with one pipe for a keyboard and one for a screen, reads the new phrase as it is shown and types back the
words that login asks for. Three logins begin with michael's one phrase. The input of the first ends when a word is
asked for: it has to say that nothing was changed, and that the phrase opens the next two shows it. Of those two the
one that finishes first counts, and the other has to be refused by its commit. The passphrase that is set is the one
michael had, so the login E2E behind it shows that the new wrap opens.

**The resident services share a memory account (MM-1c, vote 58).** Joey makes it in `main`
before its probes, and a failure is fatal. Corvus, ptyfs, diorama and the console renderer are
born under it through `joey_spawn_service`, and `stratumd` through its own record. Under
`THYLA_BOOT_PROBES`, `joey_service_is_on_its_account` checks that on ptyfs and is boot-fatal
([[sub-kernel-accounts]]).

**`/dev/pts` is grafted separately, after the swap, once ptyfs is up** — it is
not one of the carried handles because its tree does not exist until joey
spawns `/bin/ptyfs`. After the spawn and a liveness connect, joey does a fresh
open-is-connect of `/srv/ptyfs` (a 9P-mode service open yields a mountable
dev9p root) and `MREPL`-mounts it over the `pts` synthetic stub the `/dev`
(devdev) tree already provides — **no `mkdir`**, because the devdev walk is the
mount point. It is boot-fatal on failure: ptyfs has no hardware or external
dependency, so a failure there is always a defect, never an environment.

`/srv` must survive because the retired `SYS_SRV_CONNECT` bypassed the
namespace and its replacement — open-is-connect — resolves *through* it.
`/bin` exists because the disk root holds user data only; the boot medium
is bound into the namespace, Plan 9 style, so post-pivot spawns of the
system binaries resolve through [[inv-i28]].

`/lib` (B-1d) is the loader's directory. `libc.so` is every native dynamic
program's interpreter (`PT_INTERP /lib/libc.so`,
[[dec-2026-09-24-b1d-loader-shape]]), and it ships in the initrd's `lib/`
beside the binaries it serves. The disk keeps its own `/lib` (`ndb/local`,
`aurora/config`, `dosbox-x/`, the `shcompat` shim), so joey does not replace
it. Before the pivot it takes an `O_PATH` handle on the initrd's `/lib`;
after it, it makes `/lib` (idempotent) and mounts that handle `MBEFORE` the
disk's `/lib`: a Plan 9 union whose covered member keeps the disk's files in
view ([[dec-2026-09-24-union-covered-directory]], [[sub-kernel-territory]]).
Without a disk of the system's no member is `MCREATE`, so a create directly in `/lib`
is refused. With one, the pool's own `/lib` is the member that takes a create
(`sysdisk_mine`, above). The UM-6 shim mount comes after it: `bin_shim` puts
`/lib/shcompat` behind the initrd's `/bin`. A mount whose source is a union takes all of its
members ([[sub-kernel-territory]]), and the first there is the pool's own, where a host owner's file would become a program
of `/bin` for everybody; so with a
disk of the system's `bin_shim` opens the directory on that disk and not through `/lib`.
It then looks for `/bin/sh`, and says OK only when that is there. An image without the
directory says SKIPPED, and `/bin` stays as it was.
Only an image built without the LLVM fork has no `lib/`, and it skips the bind
(logged). An image that ships the dlopen prover was built with `libc.so`, so
joey stops the boot before the pivot when that image lacks `lib/`, and a failed
mount is boot-fatal ([[dec-2026-09-25-devramfs-directories]]). Until B-1d made
devramfs a tree ([[sub-kernel-content]]) the packer dropped `lib/` from every
image and this bind skipped every boot, which the soft skip hid.

**The failure branch carries a corrected comment.** When stratumd dies
before signalling, joey drains bounded and returns non-zero — deliberately
*not* calling `wait_pid`, since a long-running daemon never zombifies and
the wait would hang forever. The 16c-era comment here claimed the kernel
then took "the joey-exit-non-zero path (NOT wait_pid)". It did not: that
path is reached *through* kproc's wait, so a reap-any took stratumd's
zombie instead of joey's and extincted on "wrong pid" — destroying the
diagnostic in precisely the branch whose diagnostic mattered most. The
kernel now waits by pid (#94), so joey's own status is what the extinction
reports.

**An owner before a login.** Before each login the getty loop looks for corvus's mark
`/var/lib/corvus/unfounded` (`owner_of_the_system`). While it is there `/bin/founding` runs in
login's place, on the same descriptors, with `CAP_SET_IDENTITY` and no permission bits, paced as
logins are ([[sub-founding]], `docs/FIRST-START.md`). Only ENOENT says that there is an owner. On any
other failure joey offers nothing and looks again every 2 s (`say_unreadable`). EIO is a file server that failed
to commit and answers nobody any more: the person is told at once to switch the machine off. Another error
can be joey's own, for want of memory or a descriptor, and pass, so it is said with its number and only the
fifth in a row is taken for the disk: whoever is told to cut the power may have unsaved work. Both functions run
over a mocked open in `tools/test-joey-owner.py`. The sentence for the person goes to the console's descriptor
(`tell`), the error and its number to the log, which a graphical console does not show
([[dec-2026-12-25-the-log-off-the-screen]]). That a login or `/bin/founding` does not start is said in both
places too. A closing
machine says none of this: its file server is stopping.

**A renderer before the first login.** Where joey has started a console renderer, the getty waits until
`/dev/beacon` names a tier (`wait_for_the_renderer`), 5 s at most: the renderer says it right after it has
opened its stream, and what is written to the console before that is not on the screen. No picture is
waited for, because the stream keeps what comes, and without a renderer nothing is.

**No login on a machine that is closing.** Before it starts a login, the getty loop reads
`/ctl/power` (`machine_is_closing`). Once that says closing it says so, offers none, and goes on
reaping. The kernel would end such a login at its birth anyway ([[sub-kernel-power]]); without
the question the loop would start one after the other until the power goes.

**The adopted-orphan reaper.** A Proc whose parent exits is reparented to joey,
and its zombie waits in joey's children until joey reaps it.
`reap_adopted_orphans` drains every zombie that is ready with a non-blocking
wait-any and never blocks: it stops at 0 (live children remain) or -1 (none).
It cannot take a child joey is tracking, because every wait joey makes for a
child it spawned is by pid, and the sweep runs only between sessions in the
getty loop, never between a spawn and its wait.

While a session runs, `wait_session` waits for any child and reaps it, until login's
pid comes (2026-12-25). Until then a zombie of the session stayed for its whole length,
and at the logout that was a circle: the zombie's mappings held the home's 9P session,
login waited for the home's server, and joey for login. A server's end is said when it
happens. An orphan's line would fall into the middle of what somebody works on, so the first 32
are kept and said at the session's end, and the rest are counted.

Each reap prints one line, in one console write: whoever watched the same server says so in
the same moment. While it came in pieces, the emulated Pi's log had the Warden's words inside
("DAEMON EXITED: warden: lost cardfs", 2026-12-29), which reads as if the Warden had ended.
`tools/test-joey-reaped.py` runs the three functions over a made-up wait, with 16 planted faults. A pid
in the daemon registry is labelled `DAEMON EXITED`, a registry that overflowed
is labelled UNKNOWN, and anything else is an adopted orphan; the kernel's
adoption line (`proc: orphan pid=... name=...`) names which Proc it was. The
sweep asks for the packed wait word, so the line ends `signal=N` for a death by
note and `status=N` for an exit (operator vote 2026-10-28; docs/ERRORS.md "The
wait status"). The raw word reads 1 for every kill, which once let a debuggee
ended by EXITKILL, a faulted daemon and a program that exited 1 print the same
line. dap-probe leaves one orphan on purpose, its abandoned debuggee
([[sub-parley]]), which this sweep reaps as `signal=9`.

## Data structures

The spawn is one `t_sys_spawn_args`: flat NUL-separated argv (14 strings,
177 bytes) plus an fd list installing one pipe write-end as fds 0, 1 and 2.

## Concurrency

Sequential until the drainer's threads are spawned. They then run for the
daemon's lifetime and end when stratumd does. The ring is single-producer,
single-consumer: the reader alone writes `head` (bytes ever put), the gap
count and the ring's free bytes; the consumer alone writes `tail` (bytes ever
printed) and reads only bytes below `head`. The consumer is the printer, or,
when the printer did not spawn (`no_printer`, set on that failure, so a
forgotten store leaves no second consumer), the settle on joey's main thread.
Each publishes its index with a release store and loads the other's with
acquire, so the reader overwrites no byte the consumer has not finished with. The printer sleeps on a torpor
word the reader bumps after every put (and at EOF): it loads the word before
it checks `head`, so a put between the check and the wait changes the word
and the wait returns at once (I-9). The reader advances its two counts with
release atomics, with a full fence between the woken count and its read;
joey's exit path reads them, `head`, `tail` and the gap with acquire loads
(`sd_drain_settle`), and only polls the pipe, never reads it; it writes `tail`
only as the consumer, when there is no printer. A poll of the
reader's that fails is only a wait cut short: it still reads, so the pipe is
never left unread.

## Invariants enforced

[[inv-i28]] — every post-pivot spawn resolves its binary through `stalk`
against the re-grafted `/bin`, contained at the new root with per-component
X-search.

The capability grant is where the hardware-authority chain starts: joey
holds `CAP_HW_CREATE` and confers it on its two file servers and the warden. A file server can claim the
one page that its disk's slot is in. One whose disk is on a card gets none of it, only the open file. `CAP_CSPRNG_READ`
is needed because libsodium's `sodium_init` reaches `getrandom` before the
mount can proceed.

`coreutil-smoke` gets `SPAWN_PERM_MAY_POST_SERVICE` and no capability: it posts one
file server of its own, whose file refuses what is written to it.

`SPAWN_PERM_MAY_POST_SERVICE` is a *per-bit* delegation, distinct from
console trust: it lets stratumd `bind()` onto `/srv/stratum-fs` and confers
nothing else. The separation is what keeps the trusted-path anchor
console-attach-only (the I-27 property; no registry note yet — the console
surface is unswept).

## Error paths

Every step returns 1 and fails the boot, and every return first waits for
the drainer to catch up (above). The deliberate non-fatalities are the
drainer's two spawns.

**The `/bin/system.key` metadata probe asserts each refusal's errno
(2026-10-22, G12).** On the read-only boot FS it checks that SYS_WSTAT
refuses an empty mask, the reserved bit 6, the first bit past
`T_WSTAT_VALID`, a `_SET` time bit alone and a setuid mode with EINVAL
(-22), and a chmod and a "now" mtime with EOPNOTSUPP (-95: devramfs has no
metadata slot). It used to accept any -1, which let its "reserved bit"
leg, 0x8, keep passing after 0x8 became `T_WSTAT_SIZE` (Go Stage 5), refused
by the Dev and not by the mask. A wrong answer prints the leg and the rc
(`joey: probe SYS_WSTAT leg <n> wrong rc=<rc>`).

**The `/bin/system.key` metadata probe asserts each refusal's errno
(2026-10-22, G12).** On the read-only boot FS it checks that SYS_WSTAT
refuses an empty mask, the reserved bit 6, the first bit past
`T_WSTAT_VALID`, a `_SET` time bit alone and a setuid mode with EINVAL
(-22), and a chmod and a "now" mtime with EOPNOTSUPP (-95: devramfs has no
metadata slot). It used to accept any -1, which let its "reserved bit"
leg, 0x8, keep passing after 0x8 became `T_WSTAT_SIZE` (Go Stage 5), refused
by the Dev and not by the mask. A wrong answer prints the leg and the rc
(`joey: probe SYS_WSTAT leg <n> wrong rc=<rc>`).

## Performance

The mount is crypto-heavy and its duration varies by an order of magnitude
between HVF and TCG. That variance is exactly why the handshake is
event-driven; no timing constant appears in this path.

## Prosecution

- A new readiness signal must be emitted **after** the last fallible step.
  Any line printed before the bind is optimistic and unusable.
- A new pre-pivot mount must acquire its O_PATH handle before the swap and
  re-graft after, or it vanishes silently at pivot. That has been literally
  true since the pivot sheds the old generation (2026-09-21); before, a
  mount NESTED inside a re-grafted tree survived by accident, and the next
  one to rely on that would have broken the day the shed landed.
- **Before that: decide whether it should be a global mount at all.** If the
  served tree's authority is per-connection, a boot-time mount collapses every
  process onto init's single connection and is a privilege breach, not a
  convenience. Ask where the tree's authority lives before asking how to carry
  it. The carried handles are the trees for which "global" is the right
  answer; each later addition (`/hw/pci`, then B-1d's `lib/`) is one, and one
  candidate was explicitly refused.
- The loose-mode premise list is a claim about the whole system, not this
  file. A change that gives some other writer access to this pool revokes
  it here.
- The readiness read must keep draining, and the reader must keep owning
  the pipe. A reader that stops reading wedges the FS, and the reader must
  never call anything that can park on the console: an IM-1 episode would
  stop it for its whole length.
- joey's own code ends joey only by returning from `joey_main`. A fault, a
  kill, or a stack-canary failure (libt's `__stack_chk_fail` calls SYS_EXITS
  directly) skips `main`'s wrapper, and stratumd's last words are lost then;
  an exit added that skips it loses them again.
- A blocking reap (`wait_pid_for`) must not be reintroduced on the daemon path.
- **The mark `unfounded` gives a system to whoever sits at the console.** Nothing but an empty pool, or one that joey did not finish, may get it, and no
  pool in which corvus has an identity. A read that fails is not an empty directory.

## Seams

[[seam-791-smp1-joey]].

## Caveats

- **The V-1b-loc leg mounts a union.** `/bin` is two directories by then (`bin_shim` joins `/lib/shcompat` behind it), so
  `/viv/probe-bin` gets both with `MPHENO_LINUX`, and an exec in it is a Linux one because the member that holds the program has
  the mark ([[sub-kernel-stalk]]). An unmount takes one member, so joey unmounts until nothing is left.
- **The V-1b phenotype leg reports through a file, and joey prints what it
  holds.** joey stamps `/vivarium/pheno/rootfs/pheno-scratch` (the twin's own, where that one runs) with `??` before
  it runs the container (the pool is PRESERVEd, so a stale `OK` would pass a
  broken run), waits for it, and reads the report back from outside: `OK`
  passes, anything else is printed as the failure's marker. The buffer was 8
  bytes until 2026-10-05, so a red run printed the first 7 bytes of a report
  that names several legs at once (viv-pheno-probe's L311-L318 report
  together, `L31adL L31bdL ...`) and named one failing leg of seven. It is 64
  now ([[chg-2026-10-05-signal7-list]]).

- **joey's boot-fatal pouch provers are matched on a LEG CENSUS, and the
  census strings are not joey's to type** (count them from the header with
  `grep -c '^#define POUCH_CENSUS_' usr/pouch-hello/pouch-census.h` -- this
  line said "four" until A-6 added a fifth, which is why it no longer says a
  number).** `pouch_smoke_core` matches each
  prover's marker (`<name>: legs=a,b,c: exit 0`) rather than `exit 0`, so a
  stale binary cannot pass for one with a new leg; since 2026-09-21 the strings
  come from `usr/pouch-hello/pouch-census.h`, which the prover that prints each
  one reads too ([[sub-pouch-seam]]). `joey.c` includes it by relative path —
  the only header it takes from outside `libt`. What those provers pin is
  documented with the mechanisms they pin ([[sub-pouch-seam]],
  [[sub-pouch-net]], [[sub-pouch-fs]], [[sub-pouch-thread]]), not here.
  `/bin/go-fs` is matched the same way on `GO_CENSUS_FS`, which it prints
  from its own copy (Go cannot include the header; a disagreement fails the
  boot). joey runs it through `pouch_smoke_core` with its fds 0-2 on the
  pipe, drained to EOF before the reap because a Go panic's trace is
  unbounded. A program the build may leave out (the Go probes without the
  Go fork, the C++ prover without the LLVM fork, the storm fixture, gopls) is
  skipped only when a walk to it answers ENOENT (`optional_absent`, an
  `O_PATH` open of the same name the spawn resolves); a present program whose
  spawn fails, or any other refusal, is boot-fatal (Go-4c's `/goroot/bin/go`
  probe included). The six Go probes, Go-4c and gopls record PASS or SKIPPED
  and joey prints them in one `joey: GO-GATES` line, CL-2's prover as `cxx=`
  in `CLADE-GATES` (one write each, MISSING by default), which
  `tools/check-arc-gates.sh` reads ([[sub-substrate-gates]]). An ENOENT from a
  pool-served name is weaker than from the ramfs: a 9P walk that fails for
  any reason reaches the resolver as ENOENT, so a present gopls or storm
  fixture can skip; `--require-goroot` and `--require-gopls` (set wherever the
  pool was populated with them) and `--require-clade` turn those skips into
  failures.

- joey's **warden** spawn mask is `CAP_HW_CREATE | CAP_CSPRNG_READ | CAP_POWER |
  CAP_TCB_DIAL` (+ `SPAWN_PERM_MAY_POST_SERVICE`): the warden uses none but the first
  itself, it confers the others on the drivers whose manifests name them (tapestryd's
  entropy; the power button's driver, [[sub-shutdown]]) -- under I-2 a child holds at most its parent's caps, so
  joey must hand the warden every bit it may pass down ([[sub-warden]]).
- The keyfile is read from a literal `/bin/system.key`, in the initrd's `bin/`;
  the FHS-shaped `/etc/stratum/` placement is a deferred lift.
- The system's disk is under a key that every copy of a version has. It is there because Stratum has no
  pool without one, and it keeps nothing secret.
- An empty directory of the pool's at a place where the system has files hides nothing: the system's is
  mounted there whole. A host owner who wants a directory of the system's gone cannot say so this way.
- `--fs-workers 4` is a flat constant, not probed: in-VM musl `sysconf` has
  no substrate and reports 1, so the deployment states its worker count
  explicitly.
- The coordinator deliberately does **not** pass `--bake-owner-uid`. The
  runtime must stamp per-user files by the proxy's `SO_PEERCRED`, not force
  them SYSTEM-owned; bake-owner is host-bake-only ([[sub-substrate-build]]).
- **This dossier's `code:` list was narrowed at batch 35.** It originally
  claimed the three kernel files this sequence *traverses* — the syscall
  dispatcher, the territory core, and the 9P-over-connection transport —
  alongside the init program it actually describes. Traversal is not a sweep:
  nothing here documents those files' internals, and the syscall dispatcher had
  no other claimant, so the largest file in the kernel counted as swept on the
  strength of a boot narrative naming two of its handlers. The two others have
  real owners ([[sub-kernel-territory]], [[sub-kernel-ninep-client]]) and lost
  nothing. See [[chg-2026-08-03-syscall-abi-sweep]].

- **THE FILE THAT SURVIVED THAT NARROWING IS ITSELF ONLY PARTLY DESCRIBED HERE,
  AND THIS DOSSIER IS ITS SOLE OWNER.** `usr/joey/joey.c` is **12056 lines**
  (11578 lines / 53 functions at the 2026-09-06 re-sweep, 9771 / ~50 at batch
  35; the growth is all in the parts named below, never the bringup -- the
  `SYS_PIVOT_ROOT` line last moved 2026-05-26). What is written above is the bringup
  sequence — the daemon spawn, the readiness handshake, the attach, the pivot and
  the re-grafts, plus the service-post decision. That is a few hundred lines, and
  it is unchanged: the `SYS_PIVOT_ROOT` line last moved 2026-05-26, months before
  this dossier.

  The rest of the file is init's other jobs and nothing in the vault describes
  any of them: the long-lived-daemon registry (the adopted-orphan reaper that
  reads it is under Mechanism since 2026-10-28); the
  ~850-line identity-daemon bringup and its wire helpers; the boundary-line smoke
  suite; the exec, fork and foreign-shell gates; the login and recovery
  end-to-end runs; the **session getty loop, which is what init actually spends
  its life doing**; the language-toolchain and GL gates; and seven numbered
  regression probes. Searching the vault for the terms that name these — the
  foreign-shell gate, the identity-daemon bringup, the smoke suite, the
  toolchain gate — returns **zero notes each**.
  The 2026-09-04/05 churn enlarged exactly this region: the session getty loop
  gained the login-spawned per-user `halcyond --session` bootstrap (KT-1.5d-1a),
  and the smoke suite gained a kaua-term transport boot-prove and the VIVARIUM
  `/viv/bin` union-graft gates. The gap #177 tracks is now wider, not narrower.

  This is not a defect in what is written above, which is accurate and scoped by
  its own title. It is a defect in the **ownership record**, and it now has teeth
  the batch-35 version did not: the ratified per-surface cutover
  ([[dec-2026-08-15-cutover]]) reads `quaestor owner`'s exit 0 as *"the vault
  carries that surface, so the prose belongs there."* For this file the tool
  answers OWNED, and for eight-ninths of it that answer sends a writer to a
  dossier with no place to put what they know. Tracked as task #177 — and note
  that the in-guest test surface it contains is the userspace twin of task #119,
  which records the same gap for the in-kernel runner.

## Provenance

[[chg-2026-08-02-stratum-sweep]].

[[chg-2026-08-15-joey-boot]] is the re-sweep after Warp-2: the nine contract
steps re-verified unchanged, the service-post decision added, and the
ownership scope of this file measured.

[[chg-2026-09-06-joey-boot-borrowed]] re-verifies after the KT-1.5 + VIVARIUM
merge moved joey.c ~5659 lines: the bringup sequence is BORROWED (the readiness
token, `SYS_ATTACH_9P_SRV`, `SYS_PIVOT_ROOT`, `T_ATTACH_9P_LOOSE`, `--fs-workers`
and the stratumd spawn args have zero diff hits; the pivot line last moved
2026-05-26). The whole +1807-line growth is in the undescribed region -- the
KT-1.5d-1a login-spawned session bootstrap, the kaua-term boot-prove, the viv
`/viv/bin` graft gates -- so the caveat's line/function count was refreshed
(9771/~50 -> 11578/53) and the #177 ownership gap noted as wider.

2026-09-23 (L): `SYS_ATTACH_9P` gained its x5 flags word; the viv-channel
witness passes 0, and neither attach is caped (above).

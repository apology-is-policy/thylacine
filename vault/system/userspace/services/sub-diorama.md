---
id: sub-diorama
type: sub
title: "diorama — the synthetic Linux world in two modes, and a reformatter that must never become an authority"
parent: moc-userspace
code:
  - usr/diorama/src/server.rs
  - usr/diorama/src/main.rs
  - usr/diorama/Cargo.toml
  - usr/diorama-probe/src/main.rs
audit: hard
guarded-by: [inv-i43]
validated-by: [prose]
locks: []
hazards: []
abis: []
design: ["docs/VIVARIUM.md", "docs/IMPERIUM-DESIGN.md section 11.3 item 10"]
created: 2026-08-04
updated: 2026-12-28
---
## Purpose

An unmodified Linux binary reads `/proc/self/exe` to find itself,
`/proc/cpuinfo` to size a thread pool, `/sys/devices/system/cpu/online`
to count cores. Thylacine has all that state and none of those shapes.
The diorama supplies the shapes.

It is a device-less 9P server posting `/srv/diorama` — the fifth native
server, and the third with no hardware (the [[sub-ptyfs]] and
[[sub-corvus]] precedent), so it is not warden-bound. A container binds
its `proc` and `sys` subtrees where Linux expects them.

**What it is not is the whole design.** It is a *reformatter*: every byte
it serves is derived from a source the calling process could have read
itself. That single property is [[inv-i43]], and it is what keeps a
compatibility layer from quietly becoming a privilege — the failure this
whole class of software is prone to, because each individual step toward
it looks like an improvement.

## Contract

A read-only 9P2000.L tree whose root is the synthetic *world*, not
`/proc`. Its children are named for Linux's mount points, and a container
binds each where it belongs.

Under `proc`: `self/{exe,cmdline,status,cwd,maps,environ}`, the same file
set under every live `<pid>` (minus `environ`), plus `meminfo`, `uptime`,
`stat`, `cpuinfo` and the `sys/kernel/{ostype,osrelease,version,hostname}`
sysctls. Under `sys`: `devices/system/cpu/{online,possible,present}`, one
`cpuN` directory per CPU, and each one's
`cache/index0/coherency_line_size`.

`meminfo` has `MemTotal`, `MemFree`, `MemAvailable` and `Cached`. The third is what a program may still have: the
user pool's room, never more than is free, and with it the pages that the kernel's caches give back when somebody
asks (`/ctl/memory`'s `spare:`), which are the fourth. Until 2026-12-28 it was `MemFree` again, which counts the
kernel's reserve, that no program gets, and leaves the caches out.

**A dump-sealed native Proc answers the diorama as it answers anyone.** corvus,
login, halcyond, the home proxy and any `SPAWN_PERM_SEAL` child refuse every reader
but themselves their `exe`, `cmdline`, `cwd` and `maps` ([[sub-kernel-devproc]],
DEBUG-FS-DESIGN 3.2). The diorama reads natively as itself, so it is refused too --
no authority is added or lost. Two consequences: such a file renders EMPTY where
Linux answers `EACCES` for a non-dumpable target (tracked: it needs an error channel
through the render model), and `status`'s `Name:` is taken from the native `name:`
ledger line -- the exe basename stamped at exec, which the seal leaves readable --
so a sealed Proc is not nameless in a container's process list.

**Read-only, refused at the protocol edge.** Every write is `EPERM`
before any renderer is reached, and an open asking for write access is
refused at open rather than at write, so a caller learns where it can act
on it. That one decision removes most of the surface a `/proc` would
carry.

**Nothing is a child of a file** — `.` and `..` included, at four sites.
Walking a name from a file is `ENOTDIR`, which is Linux's own answer.

**`environ` stats as size 0, and alone in that.** Its content is a window,
so there is no total to report without reading the whole file on every
stat — and the previous answer, the *truncated* length, was a lie the
moment an environment passed the render cap. Zero is the only number here
that is not a guess, and it says the true thing: read to EOF. It also
matches the native source, which sets no size for any `/proc` file.
Deliberately not extended to the rest: their sources are bounded and one
render measures them exactly, and a stat that agrees with its read is
worth more than symmetry with a zero.

**`self` means the connection's peer** — the process that opened it,
which for a mounted tree is the *mounter*. So the tree belongs in a
per-container territory, and that is not a limitation to engineer around:
a container mounts it privately, so it gets itself by construction. The
alternative, letting a client name a pid, is the failure mode and is
deliberately not offered.

**There are two modes, and the second is not a variation on the first.**
`--vivarium <runner-pid>` (V-7) posts `/srv/viv-dio` instead of
`/srv/diorama` and filters pid **enumeration** and per-pid **existence**
to the container's process tree. `/proc/self` is unchanged in both — it
answers about the connection's own process, so a non-member reader still
reads only itself.

A malformed or missing `--vivarium` value is a hard startup failure, not
a fall back to the unfiltered mode, and the reason is the whole point:
falling back would serve the **host** view to a container.

## Mechanism

**Existence is decided by a native read, never by a table.** A numeric
component under `proc` resolves only if opening `/proc/<pid>` natively
succeeds; a `cpuN` only if the kernel's own CPU count reaches that index.
This is the invariant's mechanism and it buys a second thing: a dead pid
is an honest `ENOENT` rather than a directory of empty files, which is
how every Linux consumer detects that a process is gone.

**Three qid families, mutually non-aliasing, and the separation is
asserted.** Static nodes use their table index; a per-pid qid packs
`pid << 32 | kind`; a cpu qid sits at bit 24 with the index in the low
byte and a kind above it. Since pid 0 is never live and every static
index is small, the ranges cannot collide — and the selftest checks all
three pairings rather than trusting the arithmetic.

**Every render is bounded and truncates at a row boundary.** One fixed
buffer, every push cap-checked. The maps renderer marks its position
before each row and rewinds if the row does not fit, so the output always
ends where a parser expects.

**The `/proc/*/maps` translation is where reformatting is most visible.**
Six native columns become six Linux ones, and the interesting parts are
where the systems genuinely differ: Thylacine's device number is flat,
and vivarium reports it whole as `st_dev`, so the device column is
`major(devno):minor(devno)` as glibc and musl split a `dev_t`. On Linux the
column is always the device whose encoding `stat` returns, and a reader
compares `makedev(maj, min)` with `st_dev`; until 2026-10-06 the column was
`00:<devno>`, which agreed only below 256. A devno below 256 still reads
`00:xx`, as Linux shows a filesystem with no block device. A protection-none
guard VMA renders `---p` with no pathname and is *emitted*, because
dropping it would make the map claim the range is free.

**Where a field has no source, the file says so — and the one place that
could not omit is stated at the site.** BogoMIPS is absent because
there is no truth to tell. `procs_running` would need a live census, so
it is omitted rather than zeroed. But `/proc/stat`'s CPU line is
*positional*, so a missing middle column is a wrong answer rather than an
absent one — Thylacine has no user-versus-kernel time accounting, so all
non-idle time is reported as system, with the premise written at the
function and the note that utilization (what essentially every consumer
computes) is exactly right either way.

**The constants are the deliberate exception, and the discriminator is
one sentence.** A value derived from kernel state needs a native source,
no exceptions; a constant declaring which ABI the caller is looking at is
the phenotype speaking about itself. `osrelease` is the one with teeth:
glibc refuses to start below a minimum kernel version, so it declares
6.1 — with a `-thylacine` suffix, because Linux's own convention carries
local suffixes and anything that prints the string then tells the truth.

**Container membership is ppid-descent, and the root is *located* rather
than passed.** The entrypoint's pid does not exist yet when the diorama
must already be up to serve the pre-spawn territory mounts, so it cannot
be an argument: the roots are the runner's children minus this server,
and members are those plus their ppid-descendants to a fixpoint. Before
the entrypoint exists the set is **empty** — fail-closed, never a host
view. Stating it over a root *set* rather than a single entrypoint is
deliberate: a hypothetical extra runner child widens the view to its own
tree, never to the host's.

The descent excludes the runner itself, which is what stops this server
re-entering through the back door — it is excluded from the roots by pid,
and cannot be re-added by descent because its parent (the runner) is
never a member. Sound, but by a two-step argument that only the first
step states.

**The attach gate exists because a fixed service name fails open.**
`/srv/viv-dio` is first-come-first-served, so a second concurrent
container's runner lands on the **first** container's server — ungated,
that mounts container A's `/proc` into container B. The check cannot live
in the runner: at the moment the runner holds the connection it has
nothing to compare against (`SYS_SRV_PEER` is server-side only, the
registry's poster pid is never exposed to EL0, and every diorama's member
set is equally empty pre-entrypoint). Here the peer pid is
kernel-stamped and unforgeable.

It gates **attach**, not each operation, and that is the stronger
property: every fid descends from the attach root, so the refusal fails
the opener's `SYS_OPEN` outright — the cross-mount becomes impossible
rather than merely detectable.

**Every read is a window, and the contract is one sentence for every
node.** `render` means "the bytes at `[off, ...)`" whether the renderer
produced the whole file and had its prefix dropped, or — as `environ`
does — read only that window natively. The reasoning is recorded at the
site and is the right one: *a caller that had to know which is a caller
that can get it wrong.*

The positioned reader is **not** a drop-in for the whole-file one:
`t_pread` fails `ESPIPE` on a Dev that is not `.seekable`, and devctl is
not — so every `/ctl` source here must keep the cursor reader, and
devproc's seekability is exactly what makes the one positioned caller
legal.

## Data structures

A static node table of 26 entries, each a name, a parent index and a
directory flag — the index *is* the qid path, so a static node can never
dangle. Two dynamic families hang off it (pids, CPUs), neither of which
can be a static index because both are runtime facts.

`Render` is the bounded buffer: a fixed array, a length, and push helpers
for bytes, decimal and zero-padded hex. `Conn` is the per-connection fid
table — a fixed array of `(fid, node, opened)`, an input and an output
buffer, and the negotiated message size.

## Concurrency

None. Single-threaded, one poll loop, no locks, no shared mutable state.

**The accept loop declines rather than spins, and cites the finding that
taught it.** When the connection table is full it drops the listener from
the poll set entirely, because a full table plus a pending connection
would keep the listener perpetually readable — the accept is skipped,
nothing else changes, and the loop turns at full speed forever. This is
worth naming because [[sub-corvus]] has the same shape and does *not*
have this fix (task #149): the correction reached one sibling.

## Invariants enforced

**[[inv-i43]]** — this is its only enforcer and its whole design. See
that note for how the property is structural rather than checked.

Nothing else directly. The kernel's gates run underneath unchanged, which
is the point: [[inv-i26]]'s two-axis rule on `/proc/<pid>` control, the
capability gate on the kernel base, the per-file permissions — a read the
kernel refuses this server is a read this server cannot serve.

The one place authority *would* have diverged is handled by absence
rather than by a gate. `/proc/<pid>/environ` is owner-or-capability
natively because environments carry secrets by convention; this server
runs as SYSTEM, so it would be *allowed* to read any system process's
environment and would then hand those bytes to a client of any principal.
So `environ` exists under `self` only — where the target is the caller's
own process and the kernel's own answer is the client's own answer — and
the per-pid absence is asserted by the selftest with a failure string
naming what it is protecting.

`maps` is the second, and is handled by holding no authority rather than by
absence (2026-10-07; B-2b audit r2). A code row's addresses go only to the
target itself or to a reader with debug authority over it
([[sub-kernel-devproc]]), and over an image holding a code alias that authority
needs `CAP_JIT`, `CAP_HOSTOWNER` or `CAP_DEBUG` -- all elevation-only -- because
the kernel's image join counts the aliases as `CAP_JIT` even when no mapper holds
it. Both instances are spawned with no caps, so the kernel zeroes every foreign
code row before this server sees it; `deputy_check`, run in `main` after the
selftest, reads `/proc/<own pid>/imperium` and refuses to serve unless its
`caps` field is zero, so the property is checked rather than inherited from two
spawn masks. The cost lands on `/self` alone: a peer holding code sees its own
code rows zeroed here, and no Linux guest can hold one.

The rejected alternative is recorded and the reasoning is worth keeping:
replicating the kernel's owner check against the peer would *work*, and
was refused because it turns a component whose entire design property is
having no policy into a policy point, to serve a file no consumer reads.

**The CPU counters are the second case, closed the same way (2026-10-06).**
Since IMPERIUM-DESIGN 11.3 item 10 the kernel shows per-CPU idle time,
context switches and interrupts only to the system principal or a hostowner,
because each moves once per key of a secret typed into the trusted episode
([[sub-kernel-devctl]]). The boot's shared instance runs as SYSTEM, so the
kernel gives it the exact figures, and any principal can mount it: passing
them on would make it the deputy the gate exists to stop. So in shared mode
(`viv_runner() == 0`) `render_stat_from` withholds them from every client,
whatever the kernel told it: each `cpu`/`cpuN` line is zeros, and the
`intr` and `ctxt` lines are left out. A per-container instance runs as its
container's principal, gets `-` from the kernel for the same fields, and
renders them the same way. The two differ for the reason above: a whole line
can be omitted, and a 0 there would be a count nobody measured, but the
jiffies columns are positional and Linux's format has no dash. A line of
zeros reads as no time elapsed rather than as a plausible split. As with `environ`, checking the peer and serving exact figures to a
SYSTEM or hostowner client was rejected: it would make this component a
policy point, for consumers (`top` in a vivarium) that a hostowner can serve
natively. The selftest renders a measured, a withheld and a shared
`/proc/stat`; `diorama-probe` requires the withheld lines from
`/srv/diorama`.

## Error paths

Uniformly fail-empty rather than fail-loud, and the distinction between
"denied" and "absent" is deliberately not observable: a denied read and
an empty environment both render empty.

A dead peer renders empty for every `self` file — checked once at the
render entry rather than inside each renderer, so a peer that exited
cannot cause a read of a pid that may since have been reused. Six
assertions pin this.

Protocol errors are ordinary 9P error replies. A frame that does not
parse drops the connection; a full message buffer with no complete frame
drops it too.

## Performance

Every read re-renders from scratch, and every render re-reads its native
sources. No caching anywhere. For an introspection surface read a handful
of times per process lifetime this is the right trade, and it is what
makes the freshness argument trivial.

The one place that native re-read used to cost a syscall is the two clock
renderers, and it no longer does. `clock_pair_ns` (for `/proc/stat`'s
`btime`) and `render_uptime` each carried a private `t_timespec` mirror and
called `t_clock_gettime` raw; both now go through `libthyla_rs::time`, which
takes the #343 vDSO page first — a `CNTVCT_EL0` read, no syscall — so a
monitoring tool looping on `/proc/stat` pays no kernel crossing for the
clock (V-4c-3 SA-4). The pair reader derives *both* clocks from one counter
sample, which is strictly better than the bypass could do: `btime` is
`realtime - monotonic`, and two separately-taken samples let a preemption
between them leak into that difference. The fix lived in libthyla-rs, not
here — patching it diorama-side would only have relocated the duplication.

`/proc` enumeration re-reads the live pid list per call, so a process that
exits mid-enumeration can make a pid appear twice or not at all — a
property Linux's own `/proc` readdir shares, since its cookie is a
position in a list that moves.

## Prosecution

- **Every new file needs a native source.** The rule is at the top of the
  file and restated wherever a shortcut would tempt. A file that reads
  state through a path a native process could not use has become an
  authority regardless of its output.
- **Never accept an answer supplied by the client.** Identity comes from
  the kernel-stamped connection peer; a client-named pid is the failure
  mode.
- **A new node keeps the dirent scratch adequate.** A pack failure returns
  false *without* advancing the cursor, so a name that can never fit makes
  a client re-ask for the same entry forever. The scratch is roughly
  double the longest reachable name; a longer name needs a bigger scratch,
  not a silent truncation.
- **The two trees stay siblings.** Hanging the sysfs tree off a root that
  *is* `/proc` would put a directory in a container's namespace that Linux
  has never had. Both directions are asserted.
- **All arithmetic stays checked or saturating, parsers included.** Both
  numeric parsers once accumulated with wrapping multiply-and-add and no
  bound, which is the same class as the message-size subtraction below and
  was fixed in the same pass. In a crate that builds with overflow checks
  and abort-on-panic there is no such thing as a quiet wrap here — the
  choice is between a saturated value and a dead server.

- **Message-size arithmetic stays saturating.** See the caveats — this one
  has already been a whole-server abort.

- **The shared instance relays nothing the kernel gates by principal.** It
  runs as SYSTEM for every client, so a field the kernel shows only to some
  principals (`environ`, the CPU counters) is absent or withheld here, never
  read with SYSTEM's authority and passed on.

- **In vivarium mode, a widening is the failure.** Membership may only
  ever narrow under a partial snapshot. Any change that lets a missing row
  *add* a pid — or that falls back to the unfiltered mode on a bad
  argument — hands a container the host's view, which is the one outcome
  this mode exists to prevent.

## Seams

**No `/proc/self/fd`**, blocked on the kernel side: a cross-process fd
list of a live peer races the at-exit handle-table free. There is no
other native source, and inventing one is the failure this file exists to
avoid.

**No `auxv`** — weighed and not built: no live readers, and a
container-launched binary receives its auxv on the stack anyway.

**No cpu `topology`**, no `kernel_max` — core and cluster identity are not
derivable from the registers available, and Linux's `kernel_max` comes
from a compile-time constant with no readable equivalent. Omitting beats
reporting a different number under a name that means something else.

~~**Pid visibility is not container-scoped**, because there is no such
scoping natively… scoping it here alone would be theatre, since a
contained process that can reach native `/proc` would read around it.~~
**BUILT, AND THE ARGUMENT AGAINST IT WAS WRONG** — see the vivarium mode
above. The premise was the error, not the reasoning: a container's
*territory* is what withholds native `/proc`, and the diorama is mounted
*inside* that territory, so filtering here is not theatre but the closing
of the last hole. The code's own words: *"so the diorama cannot be a read
oracle for the surface the container's territory withheld"*, citing the
section 7.1 F6 close.

Worth keeping as a lesson about which half to distrust. The mechanism
reasoning was sound; the model of the *surrounding containment* was
wrong, and that is the more dangerous half to get wrong, because it
produces a confident argument for not building the thing.

**Pid-1 virtualization** is the surviving seam, and the code names its
shape as a known non-defect: membership is by *live* ppid chains, so a
container process orphaned by its parent's death reparents to init and
falls **out** of the container's view. It disappears; it gains nothing.
Linux virtualizes this with a pid namespace.

## Caveats

- **The saturating-subtraction fix is recent and its absence was fatal.**
  Both read paths cap their reply against the negotiated message size,
  and the negotiation accepts any client-proposed value including zero
  with no floor. A raw subtraction underflows for anything below the
  header length — and this crate builds with overflow checks and
  abort-on-panic, so that is not a wrap, it terminates the server and the
  tree dies for every mount on the box. Three messages from any process
  that can open the service reached it. Its siblings all spell the
  expression saturating; this was the outlier.

- **A whole subtree read as an empty directory, and the tests could not
  see it.** The cache-chain readdir gated on the *static* loop's cursor
  rather than the request offset — and since no static node ever has a
  cpu qid as its parent, that cursor always exits at the table length and
  the guard could never fire. Walk resolved every level by name, so the
  selftest (which drives the walk) and the in-guest probe (which opens the
  leaf by literal path) both passed. A consumer that *enumerates* to find
  the index directory — the portable way, since the numbering is not fixed
  — saw nothing. The lesson is specific: a resolution test and an
  enumeration test are different tests.

- **Membership and the pid list are read per Proc, not from `/ctl/procs`.**
  The `/ctl/procs` table holds only the rows that fit one 4096-byte
  page, and its iteration is a pre-order DFS from kproc, so on
  a busy box the container's subtree could fall past the cut and the
  member set came out empty (Task #182, behind a 64-entry table). The
  root's enumeration now lists native `/proc` (`procs::pids`, whole at any
  size, resumed by pid), and membership is decided from the parent links
  in each `/proc/<pid>/status`. Resolving one pid walks its links up
  (`viv_tree_member`): every step must lower the pid, so the walk needs no
  depth bound, and a link the kernel would not make admits nothing; an
  ancestor whose status cannot be read admits nothing below it. A pid at
  or below the runner's is refused on its number, with no read. Listing
  decides every pid in one ascending pass (`viv_tree_members`): a parent
  is older than its child, so each pid is decided from its parent's
  answer, at one status read a pid above the runner however deep the
  container has made its tree. A walk per listed pid cost pids times
  depth on every Treaddir. The selftest holds the two forms to one set
  and counts the reads of each. What is left: resolving a pid above the
  runner's costs one failed open when no Proc has it and a short walk
  when a host Proc does, so a container can time which of those pids are
  alive -- liveness seen, no authority taken. Closing it takes the whole
  pass for every lookup, or a kernel answer to "is P under R".

  **A cut text is no value.** A status is taken with one read into a
  buffer sized to the kernel's `DEVPROC_READ_BUF` (2048), and nothing ties
  the two constants. The table readers this replaced showed what a
  mismatch costs. Until 2026-11-11 their window was 2048 under the comment
  *"matches the kernel's DEVCTL_READ_BUF"*: true when written, stale since
  #210 lifted the kernel's to 4096. A table over 2048 bytes ended mid-row,
  and `57    41    sh ...` cut to `57    4` parsed as pid 57 with parent
  4, so a host pid joined the member set and resolved in the container's
  `/proc` (a visibility breach, not an authority one: the kernel still
  gates every native read; audit round 17 F2). So `parse_kv_dec` reads
  only lines whose newline arrived, and `deputy_check` refuses an imperium
  line without its newline: a status cut at `ppid:    4` names no parent,
  and a caps value cut short cannot read as zero. The selftest carries the
  cut-status vector (`a cut line parsed as a parent`).

  **The stale comment came with its own control**, in the same file and in
  the identical idiom: `// matches the kernel's DEVPROC_READ_BUF`, which is
  **correct** — that constant has never moved. Nothing about the writing
  distinguishes the two. The difference is entirely external, which is the
  argument against the idiom rather than against the author.

- **The environ caveat's trigger fired, and the answer beat the
  prediction.** This dossier said: *if a per-container instance ever runs
  as its container's principal, the per-pid form becomes servable.* A
  per-container instance landed — and it does **not** run as the
  container's principal. `/proc/self` stays peer-based and unfiltered, so
  a non-member reads only itself, and the source now carries this
  dossier's own reasoning under its own name: *"the /self/environ
  authority-coincidence argument, never a cross-boundary leak."*

  The caveat was right about the trigger and right about what would change.
  What it did not anticipate is the third option the design took: keep
  `self` peer-scoped *while* filtering everything else. The gate still
  keys on the reader, and the reader is still this server, so the standing
  form of the caveat is unchanged — a delegated-authority mechanism is now
  the only live trigger.

- **The maps path column rests on a stated premise.** A file-backed
  mapping renders the executable's path, which is correct only while the
  only file-backed regions in an address space are the executable's own
  segments. The premise is written at the site with its trigger: when a
  file-mapping syscall lands, the kernel's own line must start carrying a
  path and this branch must read it instead of substituting.

- **`/proc/cpuinfo`'s `CPU implementer` is legitimately `0x00` on some
  targets, and proving otherwise needs the right harness.** The four
  identity lines are `MIDR_EL1`'s fields (read at bring-up and surfaced as a
  `/ctl/cpu` `midr` column, since `MIDR_EL1` is EL0-trapped). QEMU's TCG
  `-cpu max` reports `MIDR_EL1 = 0x000f0510` — it deliberately does not claim
  to be an ARM-implemented part — and that is the CPU
  `tools/test-interactive.sh` runs by default, so a zero implementer is not a
  fault and not evidence the register went unread (ARMv8 requires only that
  `MIDR.Architecture` read `0xF`; an *unread* record is all-zero, a different
  thing). This cost a boot-fatal `EXTINCTION` once, when a kernel test
  asserted a non-zero implementer: `tools/test.sh` runs HVF with `-cpu host`
  (Apple silicon) while the interactive harness runs TCG with `-cpu max`, so
  **a green `test.sh` is not a sufficient gate for any assertion about a
  hardware register** — the two harnesses disagree about the hardware they
  present.

- **The proof position is the strongest in the userspace tree, and it is
  not host tests.** The selftest is ~500 lines of assertions that run
  before the service is posted and *gate the boot* — the tree walk, the
  qid families, every parser, the bounded renderer, the maps translation,
  the dead-peer renders, and the negative assertions that protect the
  invariant. It needs no VM state and no harness. Compare [[sub-aurora]],
  whose tests cannot compile, and [[sub-corvus-crypto]], whose run on the
  host but not on the device. Three crates in one batch, three different
  answers to how a thing is proved.

## Provenance
(generated -- incoming `touched` backlinks, newest first; never hand-written)

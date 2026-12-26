---
id: sub-kernel-devproc
type: sub
parent: moc-kernel-introspection
title: "/proc — per-process state and the debug control surface"
code:
  - kernel/devproc.c
  - kernel/include/thylacine/devproc.h
  - kernel/test/test_devproc.c
  - kernel/test/test_devproc_thread.c
audit: hard
guarded-by: [inv-i26, inv-i39]
validated-by: [spec-debug-stop, spec-pty-stop, prose, gate-smp]
locks: [lock-proc-table, lock-vma, lock-territory-ns-lock, lock-territory-dot-lock, lock-env, lock-wait]
abis: []
design:
  - "docs/DEBUG-FS-DESIGN.md"
  - "docs/IDENTITY-DESIGN.md section 9.8"
  - "docs/PROWL-DESIGN.md OQ-4"
  - "docs/VIVARIUM.md section 6.2"
  - "docs/IMPERIUM-DESIGN.md section 11.3 item 10"
  - "docs/IDENTITY-DESIGN.md reserved ids (none owns nothing)"
created: 2026-08-02
updated: 2026-12-26
---
## Purpose

The `/proc` Dev (`dc='p'`): a synthetic per-pid directory tree rendering process
state as text, and — since the Go-IDE debug arc — the *entire* control surface a
debugger drives. Fifteen files per pid, from `status` (Plan 9 parity telemetry)
through `mem` and `regs` (cross-Proc inspection of a stopped target) to `ctl`,
whose verb grammar carries kill, job-control stop, debugger attach, single-step,
and hardware breakpoints.

The largest single file in the kernel tree. Its size is almost entirely the debug
surface: the original P4-C Dev was `status`/`cmdline`/`ctl`/`ns`.

## Contract

**none owns nothing but itself (2026-10-06, operator vote "Plan 9's nonone";
[[dec-2026-10-06-none-owns-nothing]]).** Every owner axis asks
`devproc_same_owner`: the same principal, false whenever the target runs as
`PRINCIPAL_NONE`. So two Procs running as none are nothing to each other on the
kill gate, the I-39 owner axis and `devproc_owner_or_hostowner` (environ, sched,
imperium, status's `cpu_ns`). Self is each predicate's own arm, keyed on the
Proc; the kill gate gained the self arm its two siblings already had, so a none
Proc still kills itself through its own `ctl`. `devproc_none_walled` (the
caller runs as none, is not the target, holds no `CAP_HOSTOWNER`) refuses every
kind `devproc_read_cb` serves -- status, cmdline, ns, exe, cwd, maps, ctl's read
side, and sched and imperium, which the owner gate refuses as well -- and
devctl asks it for each `/ctl/procs` row. The wall is keyed on the CALLER: a
real reader of a none Proc sees it like any other. The capability axes are
unchanged (`CAP_HOSTOWNER` everywhere, `CAP_KILL` on kill, `CAP_DEBUG` on
debug), as Plan 9's `nonone()` exempts eve. What stays visible is Plan 9's set:
the pid under `/proc` and its stat.


**The debug predicate's read order is for legibility, not safety ((U) F1 round 2, 2026-09-23; superseded by the seal's lock, 2026-09-24).**
`devproc_debug_authorized` now ACQUIRE-loads the target's `principal_id` FIRST and
tests the `PROC_FLAG_NOTRACE` seam LAST. The order once carried the safety: a spawn
stamps the `SPAWN_PERM_*` marks and then applies the child's identity while `rfork` has
already published the child, and the ACQUIRE load of `principal_id` paired with
`proc_apply_identity`'s RELEASE so the stamp was visible. That guarantee held only for a
reader admitted BECAUSE it saw the new principal (seal round 2, F5) -- a spawn that
changes no identity publishes nothing to pair with, and a `CAP_HOSTOWNER`/`CAP_DEBUG`
caller's admission never consults the identity. Since 2026-09-24 the seal's visibility
rests on a LOCK: `proc_seal` is the only writer of NOTRACE/NODUMP and stamps under
`g_proc_table_lock`, which every caller of this predicate holds (`proc_for_each`), so
the seam load sees the target wholly sealed or wholly not, on every axis. The ACQUIRE
load stays, for C11 race-freedom.

Refusing LAST is identical in OUTCOME to refusing first, because NOTRACE is
monotonic (one-way, never cleared) and no cap holder may debug a sealed target
either -- so the order changes no verdict. The existing
`devproc.debug_authorized_predicate` NOTRACE legs (refuses the owner, refuses a
`CAP_DEBUG` holder) are the regression guard.

**The owner axis is CONDITIONAL on capability cover (2026-09-24, scripture
`389c06b9`; DEBUG-FS-DESIGN 3.1).** Same-principal is necessary and NOT sufficient:
the owner axis admits only while `(target->caps & ~caller->caps) == 0`. A debug
attach is total control, so admitting a caller that lacks one of the target's caps
would hand it that cap, and identity cannot separate the two parties because
elevation leaves the principal unchanged ([[inv-i22]]; IMPERIUM's same-principal
sub-shell). Before the rule an UNELEVATED shell passed the gate against its own
imperium-elevated sub-shell and against every member of a propagating legate scope,
borrowing a trusted-path elevation ([[inv-i25]]/[[inv-i27]]) -- the general form of
the (U) F1 side door that `SPAWN_PERM_SEAL` closed for one asset. Prior art: Linux
`cap_ptrace_access_check`, FreeBSD `p_candebug`.

Two consequences worth stating, because both look like bugs to a reader who does not
know the rule. (1) **This is where debug DIVERGES from the kill gate above**: kill's
owner axis stays unconditional, since killing a more-capable target destroys it and
never USES its authority, while debugging one does. (2) **Nothing regresses for
shell-spawned debugging**: fork-grantable caps only shrink ([[inv-i2]]), so a
spawner's set always covers its children's. Both caps words are now ACQUIRE-loaded
(`proc_become_legate_locked` is a cross-thread writer of a running Proc's caps -- the RW-5
F2 rule, which now applies to the TARGET's set too), sitting between the
`principal_id` load and the seam load so the order above is preserved. Guards:
`devproc.debug_cap_cover_predicate` (equal / superset / exact / one-cap-short /
disjoint / both cap-axis overrides / `CAP_DAC_OVERRIDE` / NOTRACE-over-cover) and
`devproc.debug_cap_cover_attach` (the same rule end-to-end through the `attach`
verb, a SEPARATE test so a predicate regression cannot hide the real path's).

**The owner axis ends at the caller's memory account (2026-12-25, DEBUG-FS-DESIGN 3.5,
[[dec-2026-12-25-debug-account]]; not booted yet).** Beside cover it asks `account_within(target->account,
caller->account)`: the target is charged to the caller's account or to one below it
([[sub-kernel-accounts]]). A program under a memory limit has its maker's principal and may have all of its
capabilities, so cover alone let it drive a peer outside the limit and have that one allocate. The two
capability axes are not bound by it, or nobody could debug a boot service from a session, whose accounts
stand beside each other. It asks for no limit, only where the accounts stand, which never changes. The
target's account answers for its whole image, because `rfork_internal` refuses to let a child under another
account have any of its parent's memory ([[sub-kernel-proc]]). It costs an owner the programs of its other
logins, each of which has an account of its own, and with them their `kstack`, `wait` and the code rows of
`maps`. Guards: `devproc.debug_stays_under_the_account` (every pair of a tree of six, on each axis),
`devproc.debug_account_attach` (the `attach` verb, from a Proc born under an account), and four programs of
`/capacity-probe` ([[sub-kernel-protect-witness]]).

**A self-read short-circuits BEFORE cover (audit F7).** `caller == target` sets
the axis by construction rather than computing cover, because for a self-read the
two sides are two separate ACQUIRE loads of the SAME word: a peer thread's
`proc_become_legate_locked` landing between them could refuse a Proc access to ITSELF,
which is reachable since `kstack` and `wait` carry no stopped-only requirement.
It cannot widen anything. The cross-Proc torn pair is sound in the other
direction and deliberately so -- the caller is read first and caps on a live Proc
only grow, so the race can manufacture a false REFUSAL but never a false
admission.

**The EXTRACTION surfaces honour the DUMP seal (2026-09-24, DEBUG-FS-DESIGN 3.2).**
One predicate, `devproc_kind_is_image`, names the IMAGE SET -- every file that hands out
something the target HOLDS: `cmdline`, `ns`, `exe`, `cwd`, `maps`, `environ`, and the
READ direction of `mem`, `regs`, `fpregs` and `kregs` (which carries `tpidr_el0`, an EL0
register). Every read site asks it through `devproc_read_sealed` with the kind it serves:
`devproc_read_cb` refuses an image kind on the seal before any formatter runs (so the
0444 files keep their ambient all-pids visibility for an UNSEALED Proc); `environ`
composes its owner-or-hostowner gate with the seal in `devproc_extract_authorized`; the
mem and regs walks refuse reads (writes are control, NOTRACE's); `kstack` and `wait` ask
too and sit outside the set. `name`, the exe's basename, is ledger (`status`, `sched`,
`/ctl/procs`), as Linux keeps a non-dumpable process's comm public. `devproc_owner_or_hostowner`
keeps its old meaning with NO seal and gates `sched`, `imperium`, `account` and, since
2026-10-06, the `cpu_ns` line of `status`; the rest of `status` is ungated. `cmdline` renders no argv yet, and its place in the set seals argv only if
argv comes from a per-Proc kernel copy, as `environ` does: argv read off the stack would
read through a vfork child sharing that stack under its own, unsealed Proc, unless
`cmdline` also joins `mem` and `maps` in the image join (H3+C Fable pass F1; the
cmdline-argv work owes the choice).

**The set took two corrections, and they are the part worth reading.** The first cut put
the seal inside `devproc_owner_or_hostowner`, wrong in both directions: it MISSED `maps`
(0444, ungated -- a sealed Proc's whole VMA table, including which ranges are
`SHARED_IN` another Proc's memory) and it CAPTURED `imperium` and `sched`, the kernel's
attestation ABOUT a Proc. Because `SYS_SET_DUMPABLE(0)` is an ungated one-way self-call,
that let any Proc in a live propagating legate scope permanently suppress the kernel's
record of its own elevation; I-25's enforcement never depended on that file, but its
observability does. The re-audit then found the corrected set still short (round 2, P1):
`ns` -- the whole mount table with source paths, ranked by this file's own comments
ABOVE `maps` -- plus `cwd`, `exe` and `cmdline` were ungated image files, and a
NODUMP-only Proc handed a debugger every byte of `mem`. Each miss had one cause: a list
instead of a property. The rule: **the seal follows the image, not the ledger** -- the
image is everything the Proc holds; the ledger (`status`, `sched`, `imperium`) is what
the kernel says about it; the control files (`ctl`, `wait`) and the kernel's own state
(`kstack`) answer to NOTRACE, and `kregs` is image for its `tpidr_el0`. The two bits are NOT synonyms: `NOTRACE` forbids
CONTROL (read by `devproc_debug_authorized`), `NODUMP` forbids EXTRACTION (read through
`devproc_kind_is_image`) -- Linux's division, where dumpability rather than the ptrace
flag governs `/proc/<pid>` content. NODUMP alone does not stop a peer that may still
DRIVE a Proc (a driver can make it disclose itself), which is why whoever guards a
secret sets both. The holder of a memory account's control guards none and is sealed
`NOTRACE` alone, by `ACCOUNT_CHILD` ([[sub-kernel-accounts]]).

**Self is exempt; otherwise ABSOLUTE.** A Proc reads itself by its own pid -- devproc
has no `self` entry -- and sealing it against itself protects nobody, since it already
holds the secret. `CAP_HOSTOWNER` does not buy through it, exactly as the `NOTRACE` seam
refuses control to every cap holder; the seat bind's own words are "physical
keys/private pixels must never be exposed through a debug attach or core dump", and
keys are extracted by READING. A deliberate divergence from Linux, where
`CAP_SYS_PTRACE` still reads a non-dumpable process. Accepted cost: a sealed Proc yields
its image files to nobody but itself; `status`, `sched` and `imperium` stay readable.

**Ordering is a LOCK, not a load order.** `proc_seal` (kernel/proc.c) is the only writer
of both seal bits and stamps them under `g_proc_table_lock`; every read above tests the
seal under that same lock and renders there too (environ under `env->lock`, the mem
copy directly -- leaves below it). ns and maps render after the lock is dropped -- a
shed can hold its `ns_lock` for about a million steps, and a fork's clone holds a
space's lock for a walk of every mapping it has -- and each asks its admission again
under the lock once the render is done, of the Proc that still holds what was rendered
(`devproc.ns_admission_after_render`, `devproc.maps_render_after_the_walk`). maps
PINS the space under the table lock (`addrspace_pin`: a lifetime reference from a live
owner -- a Proc in the table owns its space, since exec swaps it under the lock and
the reap unlinks before `proc_free` drops it) and renders it under its own lock after;
the second look checks the Proc still has that space and the code rows' verdict is
unchanged, and when an exec replaced the space it renders the new one, up to four
renders (`DEVPROC_MAPS_TRIES`) before it answers -1. A last owner's drain runs under
the space's lock, so a pinned render sees the whole list or none. The render takes
that lock with interrupts ON -- it runs under no other lock, and no handler takes a
space's lock -- so a long clone costs the reader's CPU its wait, never its tick
(audit round 39 F4). Before 2026-11-14
maps took the space's lock under the table lock (OPEN-BUGS 2026-11-14T17:55:58Z), and
until 2026-11-15 the mem copy did too, waiting there on any holder of a stopped
target's space -- an RFMEM sibling's clone included. The copy still runs inside the
hold that admitted it, but only TRIES the space's lock there (operator vote 132): a
busy space is pinned, the hold drops with nothing copied, the reader waits for the
lock outside with interrupts on and unpins, then resolves, gates and copies again from
the start, so a resume, a death or a seal in the gap is judged afresh; after
`DEBUG_MEM_TRIES` (8) walks it answers `-T_E_BUSY` (operator vote 134), never the
not-stopped -1, so a debugger can tell a busy lock from a target that resumed. Any
holder can cause it, a `maps` reader of an unsealed target included, since the lock
is not fair (audit round 40 F5; DEBUG-FS-DESIGN 3.2; ERRORS.md "The debug memory
file"). A target that has left its space to die ([[sub-kernel-death]]) can still park for
its debugger in a wait of its last drops: it answers the not-stopped -1, for there is no
memory (`devproc.mem_of_a_target_that_left`). So a read
happens wholly before or wholly after a seal, whichever axis admitted the reader,
including against a Proc that seals itself and then loads a secret, and
`SPAWN_PERM_SEAL`'s two bits land in one critical section. That holds for the
admission's monotone inputs (a Proc's seals only ever OR on; departed holders persist in
`guards_ever`). The share family's part is not monotone: it joins the image only while
the space maps shared anonymous memory, so a seal the target makes and ends between the
two walks -- by mapping and unmapping its last shared mapping -- passes a render taken
while sealed. What it can leak is the rows that changed in that window; the rest is
readable after the unseal anyway, and the copy-under-the-lock readers had the same
window between their seal test and the space's lock (audit round 39, observation). The first correction had
made this structural by composition instead (ACQUIRE `principal_id` first, seal last);
round 2 showed that held only for a reader admitted BECAUSE it saw the new identity --
not for a spawn that changes no identity, nor for a `CAP_HOSTOWNER` reader. The boundary
that remains: spawn COPIES the parent's environment into the child and the seal is not
copied, so a sealed parent's environment reads through any child it spawns unsealed
(login -> `ut`), and a `SPAWN_PERM_SEAL` child is visible, unsealed, between `rfork`'s
link and its thunk's stamp. Documented in DEBUG-FS 3.2; no secret travels that path
today.

Guards: `devproc.dump_seal_disclosure` (THE SET at the call sites: ten files read
through the real path unsealed then sealed -- image files must refuse,
`status`/`ctl`/`sched`/`imperium` must still answer -- plus a cross-principal target
pinning environ's own owner gate end to end); `devproc.debug_mem` and
`devproc.debug_regs` (a NODUMP target refuses mem/regs/fpregs READS and still takes
WRITES, each with a positive control one variable away); `devproc.dump_seal_predicate`
(seven legs: both controls unsealed, the NOTRACE-only mirror, absolute-vs-hostowner,
the same-principal peer, the self exemption, NODUMP-is-not-a-debug-refusal);
`devproc.dump_seal_scope` (the same split at the predicate level, so a predicate
regression is reported as one); `devproc.ns_admission_after_render` (ns's second look:
a hook between the two walks seals the target, exits it through the real Territory
release, or unlinks it, against a control hook that does nothing -- EACCES, the empty
file with the reader's ref the last one holding the Territory, and gone);
`devproc.maps_render_after_the_walk` (maps' window, between the pin and the render:
a page mapped there shows, so the render follows the walk; a seal refuses; an
exec-shaped swap of the space renders the new space on a second render; an unlink
reads as gone; and a second hook AFTER the render, before the read is admitted
again, where a seal must still refuse -- a read that asked before it rendered would
hand the rows out (audit round 39 F1). The idle leg reads the pin in the window;
every leg's pins are dropped, the swap's second one on the other space too);
`devproc.mem_waits_outside_the_hold` (the mem copy's busy space: a hook counts each
walk as it finds the target, before the gates, and while a leg wants the space busy
takes its real lock there -- no gate takes that lock -- giving it back at the reader's
wait point; a third hook reads the pin after the wait, before the unpin. Busy once
copies on the second walk, the space pinned at the drop and still after the wait, and
interrupts unmasked at the wait -- the same probe under the hold reads masked, the
control; busy always answers EBUSY after eight walks and seven waits; a stop lifted in
the gap is refused by the second walk's gate with the -1, and a target gone in the gap
answers -1 too (each try starts from -1, so a busy try leaves nothing behind); a retried write lands and taints; every
leg's pins are dropped. Not witnessed: the wait itself, and a pin taken after the
walk instead of inside it -- each needs a second CPU's holder or reaper).
Every seal
test sets the bit through `proc_seal`, the
production writer, and captures its verdicts before freeing its Procs.

**What 3.2 does not close:** the disclosure gate's owner axis still carries no
capability-cover condition, so an UNSEALED elevated target stays readable by an
unelevated same-principal peer -- its `imperium` file even enumerates the caps it
holds. Tracked as its own question rather than folded in, because cover exists to
stop amplification through CONTROL and a read amplifies nothing, so the case for it
here rests on secrecy and its cost (peers lose diagnostics on each other) has not
been weighed.

**Three things cover does NOT close**, recorded here because each looks like an
oversight to a reader who expects a total rule (DEBUG-FS-DESIGN 3.1 carries the
full argument). (1) It is POINT-IN-TIME: nothing records that a Proc *was*
debugged, so an equal-authority peer may attach before a target redeems a grant
and inject into the pre-elevation window -- Linux's other half, a monotonic debug
taint refusing the privilege gain, is not implemented. (2) It governs CONTROL,
not DISCLOSURE: `environ`, `sched` and `imperium` still gate on
`devproc_owner_or_hostowner`, which weighs no CAPS (it does, since 2026-09-24, weigh
the dump seal on the extraction surfaces -- see the section above; `sched` and
`imperium` deliberately remain unsealed). (3) It is a
subset test over the `caps` word ALONE, so `proc_flags` spawn perms, the
[[inv-i34]] allowance and the handle table are invisible to it -- see
[[sub-kernel-caps]] for the checklist that follows. All three are tracked, none
is a regression, and all three were in scripture before this dossier said so.

**What the seam does NOT cover, measured rather than assumed.** Inspection is
re-gated per operation (mem, regs, fpregs, hwbreak, hwwatch, step, kstack, wait).
**Run control is NOT**: `devproc_runctl_walk_cb` gates stop/start/waitstop/exitkill
on slot ownership ALONE, deliberately ("the debugger already passed the I-39 attach
gate"), so a caller that won the race to attach keeps run control over a
subsequently-sealed target. That is bounded at denial of service, because
[[inv-i26]] already lets an owner kill its own Proc -- and the BOUND, not a
re-check, is why it is acceptable. Do not "fix" it by re-gating run control: a
target must not be able to escape its debugger by self-sealing.

**`/proc/PID/imperium` (2026-09-17).** The kernel exposes the current
scope's unforgeable identity, deadline and flowing capability mask. `caps` has the
elevation-only rights that the process holds and what its scope gave beside them, so a right
that every fork may carry (`CAP_POWER`) is seen too. `imperium
--list` and the shell's fasces use this data rather than environment variables.
Plain processes report no scope. The process snapshot observes the published
scope id before its dependent fields; [[sub-imperium]] owns the display/parser.


Walk `/proc/<pid>/<file>`, read text; write verbs to `ctl`.

A qid encodes the target in its path: `(pid << 32) | subkind`, with path 0 the
apex. Every operation re-derives `(pid, kind)` from the qid it was handed — the
Dev keeps no per-Spoor state except the debug-attach flag.

`create`, `wstat`, `bread`, `bwrite`, `power` and the 9P `stat` encoding all
refuse. `.seekable = true`, because `mem` is VA-addressed and the register files
are struct-offset-addressed; without it the positioned-I/O gate rejects them
before the Dev is reached.

`mem` copies only RAM. A page the target has not faulted in reads as a hole, and
so does a device window (a driver's MMIO or PCI BAR mapping, a GPU client's
host-memory window): its address has no kernel alias to copy through and a byte
copy is not a device access, so the resolver refuses the leaf
([[sub-kernel-mmu]]; `devproc.debug_mem` reads and writes the interrupt
distributor's address through a target's `mem`, behind each memory attribute a
window can carry, and checks that a write which moved no byte stamps no debug
taint). A copy that starts in RAM and runs into a window is short at the page
boundary. That test samples every result it takes between linking its target
and freeing it, and judges them after the cleanup: an assertion that returns in
between leaves a linked, live Proc behind, and the next test that waits on a
child then wedges the boot instead of this one reporting red.

**The header.** `devproc.h` declares the two visibility predicates `/ctl/procs`
shares with `/proc`: `devproc_none_walled` (Plan 9's `nonone()`) and
`devproc_owner_or_hostowner` (the caller holds `g_proc_table_lock`). Everything
else it declares sits under `#ifdef KERNEL_TESTS` -- the tests' reach into
devproc.c ([[sub-kernel-declarations]]). The Dev itself is declared with the
others in `dev.h`.

## Mechanism

### The mode bits are documentation; the gates are at the read site

`perm_enforced` is false, so nothing consults the modes `stat_native` reports.
This is not an oversight and the file says why: the shared open chokepoint
hard-rejects before `devproc.open` runs, so a `CAP_KILL` axis *could not* live at
open. Authority therefore lives at each read and write. The four gates and their
deliberate differences are tabulated in [[moc-kernel-introspection]].

### The read dispatch is a strict partition

Two mutually exclusive machineries serve reads:

- **format-and-slice** — the whole file is generated into a 2 KiB stack buffer
  under `g_proc_table_lock`, then the `[off, off+n)` slice is copied out.
  Eight kinds: `status`, `cmdline`, `ctl`, `ns`, `sched`, `exe`, `cwd`, `maps`.
  `ns` is the one WINDOWED kind: it shares the dispatch, so the seal and the
  none wall reach it as they reach the rest, but its listing is as long as the
  mount table, so the read's offset goes to `territory_format_ns`, which
  renders that window (at most the caller's room, at most 2 KiB, ending at a
  line end), and the read copies it from its start rather than slicing at the
  offset ([[sub-kernel-territory]]; `devproc.ns_reads_past_the_buffer`). It is
  also the one kind rendered OUTSIDE the table lock: the walk takes a WEAK ref
  on the Proc's Territory, the render runs after the lock is dropped, and a second
  walk asks the seal and the none wall again. A refusal there refuses the read;
  a Proc that dropped its Territory meanwhile is exiting and reads empty; a pid
  that names no Proc any more reads as gone. A Proc holding a DIFFERENT
  Territory also reads as gone, but that cannot happen today: pids never
  recycle, and a linked Proc's Territory only goes from its own to NULL, so the
  check is a defence for a future in-place namespace swap. The weak ref keeps
  the struct and nothing else ([[sub-kernel-territory]]): a Proc that exits
  during the render still releases its namespace at death, on its own thread,
  and the render then reads an empty table; the reader's drop, after the second
  walk with no lock held, at most frees the struct, so a reader never runs
  another Proc's mount clunks or waits on its 9P server (OPEN-BUGS SA-5).
  `devproc.ns_admission_after_render`'s exit leg mounts a source in the target
  and sees the source's ref go at the exit, not at the read's end.
- **own read path** — a purpose-built function, because the content is not a
  formatted snapshot. Seven kinds: `mem` (VA-addressed), `regs`/`fpregs`/`kregs`
  (struct-offset), `kstack`, `wait` (blocks), `environ` (offset-aware over an
  unbounded file).

A census of the four registration points confirms the partition holds today:
every one of the fifteen kinds appears in the file-name table and the mode
table, and in exactly one of {format dispatch + read whitelist} or {own path} —
none in both, none in neither.

That census matters because **adding a file means registering it in four
places**, and the code flags that only one of them fails *silently*: omit the
read whitelist and the file resolves fine and reads `-1` forever. The prior
`maps` chunk shipped with exactly that omission.

### The rendered fields carry contracts a reader depends on

The dispatch above says *how* a field is served; several fields also pin *what
the bytes mean*, and a monitor or a Linux `/proc` shim breaks if they drift:

- **`threadcap:` is the thread budget** (thread-model C6, ARCH 7.3.5): the
  Proc's `thread_budget`, on its own line after `threads:`. Not `tbudget:`:
  readers match a key as a substring (joey's `proc_status_field` does), and
  `budget:` is the page budget's, so a key ending in it would be read for the
  wrong line.
- **A dead Proc's `status` keeps its peak.** It has no address space, so `pages`, `tables`
  and `file` read 0; `peak` is what the Proc kept as it left (`left_peak`), which is how
  a program that lives 200 ms is measured: read it before the wait.
- **`cpu_ns` is cumulative and monotonic** — the sum of every thread's `run_ns`
  plus what the Proc's freed threads left (`proc_cpu_ns`, under
  [[lock-proc-threads]]; `thread_reap_dead` and a joiner's `thread_free` each
  fold a thread's time in the same hold that unlinks it), so a monitor derives %CPU by
  diffing it across two polls (`Δcpu_ns / Δwall`, the htop method); the kernel
  keeps no instantaneous-rate state. It excludes only what a running thread
  has run since its last tick or switch-in (under a tick: `sched_tick` folds
  the slice so far, [[sub-kernel-sched]]; before 2026-11-10 it was the whole
  time since the switch-in, which for a loop inside a syscall body had no
  bound). **It is owner-only since 2026-10-06** (IMPERIUM-DESIGN 11.3
  item 10): a reader that is neither the Proc's owner nor a `CAP_HOSTOWNER`
  holder reads `cpu_ns: -`, because the trusted episode's authority accrues CPU
  time once per key and the number would publish a typed secret's cadence.
  `format_status` takes the caller to ask `devproc_owner_or_hostowner`, the
  predicate the `CPU_NS` column of `/ctl/procs` uses too ([[sub-kernel-devctl]]
  has the reasoning and the system-wide counters).
- **A `maps` row's perms end in `s` for memory another address space may map
  too** (`maps_class`'s share flag): a `SHARED_IN` mapping (another Proc's
  memory) and, since 2026-11-14 (operator votes 117 + 119), an
  `ANON_SHARED` one, the memory a fork shares, whose type word is `shared`. A waterhole's is
  `waterhole`, and its mappings are SHARED_IN.
  Every other row ends in `p`. A Linux reader tells `MAP_SHARED` from
  `MAP_PRIVATE` by that letter, so a shared mapping printed `p` would read as
  copy-on-write memory. Witness: `devproc.maps_shared_anon` (a shared and a
  private mapping side by side: `rw-s 0x0 shared - -` and the control
  `rw-p 0x0 lazy - -`).
- **`name` is unforgeable.** It is the basename of the *resolved* binary path
  (from the Spoor's #66 namespace name via `exec_setup_from_spoor`), never the
  caller-controlled `argv[0]` — so a process cannot spoof its own name in
  `status`. The boot chain (kproc/joey), which predates any namespace, is
  stamped its literal.
- **`exe` and `cwd` are bare bytes** — no trailing NUL, no newline — because
  `readlink("/proc/self/{exe,cwd}")` yields a bare path and a terminator would
  land inside every consumer's buffer. They differ on emptiness: `exe` is
  **empty-is-valid** (kproc, the blob-loaded `bin/joey`, or any Proc whose `Path`
  alloc failed genuinely have no name — I-33 makes that cost only this file's
  content; the read returns 0 bytes, never -1), while `cwd` is **never empty for
  a live Proc** (a NULL `dot_path` renders `"/"`, `territory_getdot`'s contract).
- **The qid disambiguates pid 0.** Path 0 is the dev apex, so kproc (pid 0) is
  encoded `(0 << 32) | PQS_PID_DIR` = 1, distinct from the apex — without the
  nonzero subkind kproc's directory would collide with the root.
- **`ns` renders a conditional `root: pheno-linux` final line** only for a
  Linux-phenotype Territory, whole-line-or-nothing so an existing parse is
  unchanged.

### The debug attach slot is a bare pointer, and that is sound

`Proc.debug_owner` holds the `/proc/<pid>/ctl` Spoor that claimed the debugger
slot. It is an **identity token, never dereferenced** — attach claims it, detach
and the ctl-fd close hook release it, and every comparison is pointer equality.

Two properties make that safe, and both are external to this file:

- **Pointer identity survives pid reuse.** A reused pid carrying a different
  `debug_owner` simply does not match.
- **The pointer can never dangle.** `spoor_clunk` runs the Dev's close hook
  exactly once, on the last ref drop, *before* the storage is freed. So the slot
  is always cleared before the Spoor it names can be reallocated. If the close
  hook were ever made conditional, or the free reordered ahead of it, this whole
  design becomes a stale-pointer match.
- **The release gate is atomic, and must stay so.** The close hook *is*
  conditional — it releases `debug_owner` only when the ctl Spoor's
  `CDEBUGOWNER` flag is set — so that flag is read and written through
  `spoor_flag_get`/`spoor_flag_set`, not a bare `|=`. The Spoor's `flag` word is
  RMW'd cross-domain (a fork shares the Spoor, and `fcntl(CNONBLOCK)` writes the
  same word, under a table lock), and a non-atomic RMW that dropped
  `CDEBUGOWNER` would silence the release and hand the design straight back the
  stale-pointer match the bullet above rules out. The atomic accessors are what
  keep that ruling true under a concurrent `fcntl`.

The close hook runs **outside** `g_proc_table_lock` — a precondition, not an
observation. It is reached from `handle_release_obj` and from the last-thread-out
close at exit, and both have dropped the lock; the hook then takes it via
`proc_for_each`. A future close path that still held the lock would deadlock.

### Die-with-launcher: the exitkill release

Slot release has two outcomes, not one. Releasing an **attached** target resumes
it — the Plan 9 NoStrand discharge. But a debugger that *launched* its target and
marked it `exitkill` (the `ctl` verb, the `PTRACE_O_EXITKILL` analog) gets the
opposite: `devproc_debug_release_cb` sees `debug_exitkill && state == ALIVE` and
`proc_group_terminate`s the target instead of resuming it, because
NoStrand-resuming a launched child would orphan it to init to run forever — the
debugger-launched-orphan leak. The #811 death cascade wakes the debug-parked
threads by their **rendez blocked-on, not `debug_stop_req`**, so each hits the
EL0-return die-check (death wins over the stop) and terminates; the last out
ZOMBIEs and init reaps. The death records `SIGKILL` (`proc_group_terminate(p,
NOTE_SIG_KILL, "debugger exited")`, gcpark-b 2026-10-12), so a waiter's packed
word reads it as killed, as `PTRACE_O_EXITKILL` would. The mark dies with the slot, and the release also
`hwdebug_*_clear_all`s the target's breakpoints and watchpoints — an orphaned
target left armed would re-trap forever.

The trigger is subtler than "debugger death", and the file is explicit (audit
F1): the release-cb runs on the **target** and cannot observe the debugger's
liveness, so it fires on any ctl-fd close of a marked ALIVE target without a
prior explicit `detach`. The load-bearing case is death (the #68 close-at-exit —
the leak scenario); a live debugger's bare close of a marked launched child also
terminates it, which is correct (an ephemeral launched child, within the slot
authority that already permits kill). An explicit `detach` clears the mark first,
so a launched target survives **only** via detach. Modelled by
[[spec-debug-stop]]'s `EventuallyLaunchedDies` (the `BUGGY_EXITKILL_IGNORED`
counterexample resumes even a launched target). The SA-1 ordering — clear the
stop flag and focus **after** the terminate — keeps the stop from outliving the
now-NULL owner.

That ordering had a window, and it was not in this file (2026-09-29). A parked
thread that had just passed its park's death check, before the terminate
landed, would then read the cleared stop and `eret` into a group that was
already dying. A `start` sent after a `kill` has the same shape. The park now
re-checks death after its wake condition passes. The terminate is stored before
the clear the wake condition reads, both RELEASE, so the ACQUIRE re-check sees
it and the thread dies without reaching EL0 ([[sub-kernel-death]]). The spec's
clean held configuration found it, and `BUGGY_NO_DEATH_RECHECK` and its tail
twin keep it found. The release keeps terminate-then-clear. The order is sound
because of the re-check, and the code comment at the release says so.

### The birth hold: stop converts, start and detach release, a close keeps

(2026-09-29, [[sub-kernel-birth-hold]].) A child spawned with
`SPAWN_DEBUG_HELD` is parked in front of its first instruction when its
launcher attaches. The run-control verbs treat that hold by their own meaning:

- **`stop` converts.** `proc_debug_stop_deliver` first, then the hold is
  cleared (`proc_birth_hold_convert_locked`), in one `g_proc_table_lock`
  section. The birth park reads the hold before the stop flags, so it sees one
  of the two at every instant, and the child never runs between the writes.
  The conversion refuses when no stop is pending and leaves the hold standing,
  so a verb that cleared before it delivered would leave the child held rather
  than open an instant nothing could observe. From then on it is an ordinary
  debug stop.
- **`start` releases.** The hold is cleared first, so the resume's wake finds it
  already gone.
- **An explicit `detach` releases.** Detach is the debugger's deliberate choice
  to run the target, so it clears the hold before its resume.
- **The implicit release keeps the hold.** The ctl fd closing without `detach`
  (`devproc_debug_release_cb`) clears the stop, or terminates under exitkill,
  and leaves the hold alone. The hold is the spawner's, not the attach slot's.
  A debugger that dies after attaching but before stopping leaves the child
  parked, and the spawner's death then kills it by the orphan rule.

A held child that has not been converted has no debug stop pending, so it is
not fully stopped, and `mem` and `regs` refuse it until the `stop` lands. The
debugger's first `stop` is therefore both the conversion and the gate opening.
`waitstop` alone does not return for a held child: the scan that `stop` and
`waitstop` wait on (`devproc_stopscan_cb`) counts a target stopped only when
`debug_stop_req` is set and every thread is parked. A birth hold, or a job
stop, parks every thread with no debug stop, and reporting it as stopped would
hand the debugger a refusal on its next read (audit round 1, F2). A dying
target (`group_exit_msg` set) reads as gone, and the wait ends: its stop will
never take, the stopped-only surface refuses it anyway, and its last thread
no longer parks for a stop while it closes its handles (DEBUG-FS-DESIGN 5g),
so waiting for it to read as parked would last the whole close. A `stop` at a
dying target sets nothing: a dying Proc takes no new stop
(`proc_debug_stop_deliver` refuses it under the table lock).

`step` waits on its own scan (`devproc_waitscan_cb`, given the slot owner's
ctl), and a released slot ends that wait too. A `detach` from another thread
of the debugger resumes the target, whose step trap then finds no owner and
delivers no stop, so a wait for the re-stop would last until the target exited
(audit round 2, F6, 2026-09-30). A close of the ctl fd cannot land mid-step:
the writer holds its Spoor for the whole write, and the close hook runs only on
the last drop (#844). A dying target reads as gone to the step's scan as to
`stop`'s (audit round 3). The scan's state reaches the wait only through
`devproc_wait_verdict`: stopped, gone, released and denied end it, and
anything else polls on (`devproc.debug_stop_start_resume` legs (g) and (f)).
Only a re-stop completes the step: the write returns its byte count for
stopped, and fails with `T_E_SRCH` for gone and for released, as ptrace(2)
answers `ESRCH` for a tracee that does not exist or is not traced by the
caller; a denial fails it as well (`devproc_step_result`, which leg (g) asserts
through its test hook). Until 2026-10-05 a step whose slot a `detach` released
returned success.
`/proc/<pid>/wait` is not slot-bound: it passes no ctl and waits for a stop or
the exit.

A step belongs to its slot. A whole-Proc stop cancels a pending step (8a-2c
F1), and so do a `detach` and the close's release: each calls
`proc_debug_cancel_steps_locked`, which clears every thread's armed step and
step-over, so the next attacher never meets a stop it did not ask for (audit
round 3, RF7; `devproc.debug_release_cancels_step`).

### Two stop owners, one park

A thread parks on its own `debug_rendez` for either of two independent reasons:
the debugger's `debug_stop_req`, or job control's `job_stop_req`. The park
predicate is their disjunction; each owner clears only its own flag. A held
child also parks there, at its birth, but the hold is deliberately not a third
owner. It stays out of the disjunction and is read only by the birth park
([[sub-kernel-birth-hold]]).

The debug-fs surface deliberately reads **`debug_stop_req` alone**. A Ctrl-Z'd
process is parked on the same rendez, but it is not debugger-stopped, and must
not become debugger-*readable* to whoever holds a ctl fd without having issued
the debug stop. The code carries an explicit "do NOT generalize this read"
marker on that predicate.

The `suspend`/`resume` verbs are the job-control side, gated by the *kill* gate
rather than the debug one — stopping is strictly weaker than the killing that
gate already permits, so they add no authority. Unlike the debug `stop`, they are
unconditional and non-blocking: the target cannot catch a `/proc` suspend, exactly
as it cannot catch a `/proc` kill.

### Fully-stopped is a conjunction, and death wins

Cross-Proc reads of memory and registers require the target to be *fully
stopped*: ALIVE, with a debug stop pending, with no pending group-exit message
and no exec claim, and with every non-EXITING thread parked on its own `debug_rendez` **and**
off-CPU. Each conjunct closed a real failure:

- the off-CPU spin, because a thread mid-context-switch still reads on-CPU while
  its saved frame is being written;
- the parked check under each peer's own wait lock, because that is the lock the
  park's register-then-observe takes — so it can never confirm a thread that is
  about to proceed to EL0;
- the group-exit check, because a dying target's threads go EXITING (which the
  parked scan *skips*) and then write their context outside the global lock. Death
  wins over a stop, everywhere.
- the exec-claim check (thread-model C5, SF-1), for the same reason: while
  another thread's exec holds the target, its doomed threads go EXITING, so the
  scan would read a parked execer as the whole target. No stop parks an exec
  ([[sub-kernel-jobctl]]), and this refusal keeps it so for the readers.
  Witness: `devproc.debug_regs`'s exec leg.

### The park predicate lied about a thread on its way out

Two of those conjuncts — registered on the debug rendezvous, and off-CPU — both
hold on a thread that is **leaving** the park, and for a reason that lives in
another subsystem: the waker sets the thread runnable and queues it, but
deliberately does **not** clear the blocked-on registration, because only the
owning thread may clear it, so the group-terminate cascade can read it under the
wait lock.

So between a resume's wake and the thread actually being dispatched, the
registration is stale and the predicate says *parked* about a thread that is
about to run.

The consequence is worth following all the way down, because the shape of the
damage is not where the defect is. A stop issued while a prior start's wake was
still undispatched finds the stale park, the blocking wait returns immediately,
and the read that follows lands after the thread has been dispatched and cleared
its registration but before it has re-parked. The fully-stopped conjunction is
then false, and the caller receives **a bare denial it cannot distinguish from a
real authorization refusal** — so the debugger treats a transient as fatal, and
the process supervising it exits non-zero.

**A single return value for "not permitted" and "not yet" is what turned a race
into a fatal.** The race is a one-in-eighty event; the ambiguity is what made it
unrecoverable. That is this surface's error-path posture — everything is one
value — colliding with a state that is genuinely temporary, and it is the
strongest argument the file offers for eventually distinguishing them.

It surfaced only under hardware-accelerated virtualization, because the faster
processor widens the undispatched window. Substrate again deciding whether a
latent race is observable.

**The fix is a third conjunct — the thread's own state — and its three
properties are worth separating**, because any one of them alone would have been
a working fix rather than the right one:

- **It only narrows.** The added term can turn a true into a false and never the
  reverse, so nothing becomes newly readable. On a privilege surface that is the
  only direction a change can move and still be safe by construction rather than
  by argument.
- **It converges.** A runnable peer is dispatched, re-checks its condition, and
  re-registers as sleeping — so the poll terminates rather than spinning on a
  state that never settles.
- **It composes.** A job-parked thread is also sleeping, so a debugger stopping
  an already-job-stopped target still reads fully-stopped immediately, which the
  design elsewhere depends on.

**The stepping path needed no change, and why not is the interesting part.** It
polls the full stopped-conjunction, whose stop-requested term already rejects the
stale window. A stop caller has no such discriminator **because it sets that
flag itself before waiting** — so the one term that serves both callers had to be
the thread state. A discriminator that one caller establishes cannot discriminate
for that caller.

**No model changed, and the reason generalizes.** The formal model has an
*abstract* parked state; the defect lived in the implementation's **two-field
encoding** of that state, which admitted a configuration the model does not have.
The fix moved the implementation toward the model rather than the model toward
the implementation, so the model stayed the gate. **A correct model does not
guarantee a correct encoding of its states** — the gap between an abstract
predicate and the fields standing in for it is a place defects live, and it is
invisible from the model's side.

The decision is extracted as a **pure function** of the three inputs, so it is
assertable without constructing a thread. Both layers are probed separately, and
the reason is exact: they are blind to each other in **both** directions —
dropping the term fails only the pure assertion, while hardcoding the argument at
the call site fails only the walk, with every pure assertion still green.

### Every guard on an image is asked of every Proc that maps it

The gate weighs the target's caps and the target's seal bits, and for most of
this file's life that was the whole answer -- because a Proc and its image were
the same thing. They are not. The image lives in the `AddrSpace`, and
`rfork(RFPROC|RFMEM)` hands it to a second Proc.

So the shape that breaks the per-Proc reading is not exotic: an elevated parent
vforks, the child is born with the elevation-only caps carved away ([[inv-i2]]),
and the child is now a **lower-authority Proc holding the higher-authority
image**. A peer that merely matches the child covers it, attaches, and writes the
parent's live memory; the parent returns into it out of `vfork_await_release`.
No redeem, no elevation, no exotic call -- musl's `posix_spawn` builds this on
every invocation. The seals failed the same way round, and worse, because they
were the defence one would reach for: `NOTRACE` on the parent did not refuse an
attach to the unsealed child, and `NODUMP` on the parent did not refuse reading
the child's `mem` or `maps`.

`proc_image_join_locked` is the answer, and the reason it is exact rather than
best-effort is that it is recomputed **per operation, under `g_proc_table_lock`**
-- the lock every gate on this surface already holds, and the lock
`proc_exec_replace` swaps `->as` under. A fork racing alongside cannot defeat it:
a child published after the check is bounded by the parent the check already
weighed. Cover must cover the union; `NOTRACE` on any mapper refuses; `NODUMP` on
any mapper seals `mem` and `maps` and nothing else, because those two are the
only image files served out of the address space rather than out of the Proc.

The walk is skipped entirely when `addrspace_ref_count == 1`, which is almost
always, so the ordinary debug operation pays nothing for it.

Since operator vote 120 (2026-11-14; DEBUG-FS-DESIGN 3.4) the image also reaches
across address spaces: a shared anonymous Burrow a fork mapped into a second
space is part of both images, and since vote 122 the share family's record holds
every member's caps and guards ([[sub-kernel-proc]]). So cover must cover every
Proc in the family, `NOTRACE` or `NODUMP` on any of them refuses, and a debug
write through one side taints the other side's image. The witnesses fork a real
`addrspace_clone` and run the publication as `rfork_internal` does, each against
the same fork over a private map: `devproc.share_join_cover` (a peer covering only
the stripped child is refused it), `devproc.share_join_elevation` (neither side
elevates while mapping the Burrow; unmapped, the parent does),
`devproc.share_join_seals` (`NODUMP` taken after the fork reaches the child
through the stamp, taken before it through the publication; `NOTRACE` after
the fork refuses control) and `devproc.share_join_taint` (the child's taint
reaches the parent's image but not its word, outlives the parent's unmap, and
still refuses its elevation). `devproc.share_join_fork_and_exec` runs the
fork's taint inheritance and the exec swap on a kernel-thread child's own
thread: its grandchild is born tainted and its exec puts the taint on its word,
and over a private map neither happens. `pts.bind_weighs_shared_taint`
([[sub-kernel-pts]]) is the interaction gate's witness. Five cover the family
itself: `devproc.share_family_rival_fork` (two clones before either publication;
the second publication moves its child onto the parent's family and hands its
spare back and records its child's caps in the parent's family -- the first
publication's own record, read before the rival runs, holds none of them (audit
round 38 F1: read after it, the control contradicted the claim) -- so a stamp
through that child reaches the parent; one live record after), `devproc.share_family_counts_every_piece` (an `mprotect` split counts
three pieces; with two left the parent does not elevate, with none it does) and
`devproc.share_family_lifetime` (one record per sharing fork, kept by the parent
after the child's space goes, freed with the parent's; none for a private fork),
`devproc.share_family_second_fork_adopts` (a second fork's clone takes the
parent's family and its reference; the publication hands nothing back) and
`devproc.share_family_fork_in_flight` (audit round 37 P1-1: a clone, then the
parent's unmap, a stamp through the first child and a propagating elevation;
the carve with the caps read before the clone carries none of it, the carve of
a fork begun after the elevation does). Only a fork from EL0 clones a space, so
the publication's call site, the spare put after the hold and the caps read
before the clone in `rfork_internal` are checked by review alone. The join reads the family in O(1);
vote 120's walk of the space's mappings, unbounded under the global lock (audit
round 36 F1), is gone.

### The register write has a privilege guard

Applying an edited `regs` struct writes x0–x30, SP_EL0 and ELR_EL1 — and
**never SPSR_EL1**. An arbitrary saved program-status register would let the
target `eret` to EL1. The read reports it; the write drops it, at any offset,
because the write path rebuilds the whole struct and overlays the caller's slice
before applying.

### kstack is the one relaxed gate — and it splits by capability

The settled-thread kernel backtrace deliberately drops the fully-stopped
requirement: any I-39-authorized caller may read a thread's kernel stack whenever
that thread is off-CPU, which is what lets it show a thread blocked *deep* inside
a syscall — something a debug stop, which parks only at the EL0-return tail,
structurally cannot.

Its output then splits on capability: raw slid kernel addresses reveal the KASLR
slide (an I-16 secret gated elsewhere behind `CAP_HOSTOWNER`), so the raw
columns go only to the `CAP_DEBUG`/`CAP_HOSTOWNER` tier. The owner axis gets the
symbolic `name+offset` form, which is link-relative and therefore
slide-independent — and which *is* the "why is it hung" diagnostic. Frame 0 is the
thread's resume PC and is named at itself (a thread that has never run resumes at
its trampoline's first instruction); every later frame is a saved return address and
is named at its call, the instruction before it, with the return address's own
offset, so `name+off` equals the link column the debugger tier sees and a frame whose
call ends its function (a noreturn callee) is not named after the next one
([[sub-kernel-halls]]; `devproc.debug_kstack_names_returns_at_call`, 2026-10-28).
`kregs` splits the
same way: its kernel half (`x19`–`x28`, `fp`, `lr`, `sp`) is filled only for that tier,
because a parked thread's `lr` is the return into `sched` and gives away the slide as
surely as a raw frame; the owner axis reads those fields as zero and keeps `tpidr_el0`
(2026-09-24 -- kregs had gone to the owner axis unconditionally since 8a).

### A tid names its thread; one gate guards the set of tids (thread-model C7)

`/proc/<pid>/thread/` lists a Proc's live threads and `/proc/<pid>/thread/<tid>/`
holds four files, `regs`, `fpregs`, `kregs` and `kstack` (DEBUG-FS-DESIGN 5h).
A per-thread object's qid path is `(tid << 32) | PQS_TID_FLAG | kind`, and its
`qid.vers` carries the pid -- Plan 9 devproc's own trick, since the high half no
longer has room for both. Every decode site goes through `devproc_qid_pid` /
`devproc_qid_tid`, never `path >> 32`, so a tid can never be read as a pid.
Every use re-resolves pid -> Proc under `g_proc_table_lock` (`proc_for_each`) and
then the tid in that Proc's list under [[lock-proc-threads]]
(`devproc_tid_thread_locked`, which never returns an EXITING thread).

The per-thread files add no reader of their own. Each reuses the Proc-level
callback with a named tid where the Proc-level file passes `-1`
(`devproc_named_thread`: the named thread, else the focus, else main), so every
gate a Proc-level file has -- I-39, the seals, fully-stopped for the register
files, the off-CPU rule for `kstack` -- is the same code on both. Two rules are
the layer's own:

- **A thread that has gone is refused, never answered by its focus.** An open
  per-thread file or tid directory whose thread has exited returns the bare `-1`
  a program sees as `I/O error` (`regs`, `kstack`, the directory's listing; the
  walk to a tid that does not exist is the not-found case); falling back to the focus would
  silently show another thread's state under the departed tid's name.
- **A thread object writes only its register files** (`devproc_write`'s first
  gate). The walk makes no thread `ctl` or `mem`; the gate refuses one forged
  from the qids it does make, so the debug slot stays owned by the Proc-level
  `ctl` alone (vote 2026-10-29: no per-thread ctl).

The listing and the walk to a tid share one gate,
`devproc_threads_visible_locked`: the owner or `CAP_HOSTOWNER` (the
`/proc/<pid>/sched` gate, which already lists every thread) OR debug authority
(I-39, so a `CAP_DEBUG` debugger reaches the files it may read; that axis refuses
kproc and NOTRACE). The set of tids is what the gate protects: a walk that
answered for any tid would disclose the set one guess at a time, so a tid behind
the gate and a tid that does not exist both answer not found. `..` from a tid
directory goes to `thread/`, and from any pid file to its pid directory.

A debugger steps one thread with `step <tid>` on the Proc's `ctl`
(`parse_ctl_step_tid`; `step` alone keeps the focus). The step arms the named
thread and resumes the whole Proc: peers run until the stepped thread's
single-step trap re-stops the Proc and focuses it, and the breakpoint step-over
is per thread (`hwdebug_switch_in` applies it only to the armed thread), so no
peer runs past a breakpoint unseen. That is GDB's default; Linux's
`PTRACE_SINGLESTEP` keeps peers stopped.

### readdir is a cursor over the live table, with no snapshot

`ls` on devproc was `EOPNOTSUPP` until C7 (seam-932's devproc half). The root
lists pids -- a caller running as none sees only its own (the `/ctl/procs`
rule) -- a pid directory its files and `thread/`, a thread directory its live
tids, a tid directory its four files. An id listing keeps nothing between calls:
each pass takes the next `DEVPROC_READDIR_BATCH` (16) ids at or above the cookie,
ascending, under the lock, and one call may run several passes. The cookie is
the id plus one (the position plus one in a fixed directory), so it is strictly
increasing and never 0. Ids are never reused but by an exec's pid move, which
keeps the pid in use (ARCH 7.3.4), so no cookie ever names two objects; an id
created mid-listing appears if it lies past the cookie, and one that ends is not
listed again. A directory whose Proc or thread has gone lists as `-1`.

The cookie lives in the directory's cursor (`Spoor.offset`), and a walk from the
directory clones it, cursor and all. So an `openat` from a `/proc` directory a
readdir had read used to open `status` at the cookie's byte (the pid, ppid and
name lines lost) and a child directory's listing empty; Rust std's
`remove_dir_all`, Go's `os.RemoveAll` and gnulib's fts walk that way. Every
open now starts at 0 (`dev_simple_open`, [[sub-kernel-dev]]; audit round 29
F1), and `devproc.open_rewinds` holds it: a root whose cursor is a cookie, a
clone shown to carry it, an open that starts at 0, a read from the first line.

## `status` gained `tables:` and `file:` (2026-09-23; B-1a' audits F1 and F8)

`/proc/<pid>/status` reports, after `pages:` (the address space's holder
count under its I-32 cap: data pages, the pagemap nodes that index them and,
since the round-1 close, the hardware page tables the space grew), a
`tables:` line with the page-table count alone (`AddrSpace.pgtable_pages`)
and, since the round-2 close, a `file:` line with the mapped FILE pages
(`AddrSpace.file_pages`: the Image cache's pages this space maps, charged per
leaf -- the round-2 audit's F8), so a reader that wants the data census
subtracts both (`/capacity-probe` does; [[sub-kernel-protect-witness]]).
`peak:` is the holder count's high-water mark, tables and file pages
included. Both are telemetry; no policy reads them
([[inv-i32]], [[sub-kernel-mmu]]). Not yet in the Operator's Manual: the
manual has no `/proc/<pid>/status` section, and the prowl telemetry
sub-chunk that adds one folds `tables:`, `file:` and `/ctl/memory` in.

## `status` shows a zombie's death signal (2026-10-12; gcpark-b audit F6)

A zombie's block is `exit:` (the exit status) and, when it died of a note, a
`signal:` line with `Proc.term_sig`, the signal its parent's packed wait word
reports. The exit status alone reads 1 for both a death and an `exit(1)`.
Read under `g_proc_table_lock`, as `exit:` is; `term_sig` is written before
the ZOMBIE transition under the same lock ([[sub-kernel-death]]). Witness:
`devproc.zombie_status_signal` (a `snare:abort` zombie shows `signal:  6`; an
`exit(1)` zombie, one variable away, shows none).

## `status` shows a job-stopped Proc STOPPED (2026-11-12)

The `state:` line is `proc_state_word` ([[sub-kernel-proc]]), the word
`/ctl/procs` prints in its STATE column: `ALIVE`, `ZOMBIE`, `INVALID`, and
`STOPPED` for an ALIVE Proc under a job stop that is not dying (Plan 9's
`Stopped`, the Unix `ps` T state). Before, `status` read `ALIVE` for a
job-stopped Proc while `/ctl/procs` read `STOPPED`. The readers that moved
from that table to `/proc` because one read of the table can be cut (`ps`,
`prowl`; [[sub-kernel-devctl]], [[sub-libthyla-rs]]) need the same word from
here. A debug stop still reads `ALIVE`: that stop is the debugger's own view
(I-39), which `wait` reports. `dap-probe`, the one in-tree reader that
compares the word with `ALIVE`, does so on a debug-held child. The flags are
read atomically under `g_proc_table_lock`, which the read's table walk holds
around `format_status`. Witness: `devproc.read_status_format` job-stops a
linked Proc and reads `state:   STOPPED` through the real read path, then
continues it and reads `state:   ALIVE`, one variable apart. Decided under
the operator-away grant; ratification owed.

The `name:` line prints `Proc.name`, which holds only printable ASCII
graphics since the same day (`proc_set_name`, [[sub-kernel-proc]]): a file
name with a newline in it cannot forge a second `state:` line here.

## `account` (2026-11-03; MM-1b)

`/proc/<pid>/account` is the text view of SYS_ACCOUNT's query, for the shell and
diagnostics, rendered from the same fill ([[sub-kernel-accounts]]). It takes `sched`'s
posture: 0400, owner or `CAP_HOSTOWNER` at the read site, and it reads through a dump seal
because it is telemetry and not the image. `format_account` runs under
`g_proc_table_lock`, which keeps the Proc and so its account reference alive, and the fill
takes no lock. `PQS_ACCOUNT` takes the file's place in all four of the registries a
readable file needs. Nothing may parse the text to decide policy.

## Data structures

The Dev owns none. Every piece of state it manipulates lives on `struct Proc`
(`debug_owner`, `debug_exitkill`, `debug_stop_req`, `debug_focus_thread`,
`debug_hw`) or `struct Thread` (`debug_trapframe`, `debug_ss_armed`,
`debug_stepover_va`, `debug_rendez`).

What the file does own is a family of ~10 `proc_for_each` context structs, one
per operation, each carrying `target_pid` + the caller + operation arguments +
a `result` field. They are stack-local to the syscall, so they need no lifetime
discipline of their own.

The hardware-debug table is lazily allocated and **pre-allocated outside the
lock**, then installed by the callback if the target has none — because the
allocator may not run under a spinlock. A spare not consumed (the target already
had a table, or the gate refused) is freed by the caller.

## Concurrency

**The file never holds a `struct Proc *` across a lock drop.** Sixteen
`proc_for_each` sites; every operation is *resolve by pid under the global lock,
authorize, act, return a status code*. The blocking waits re-resolve on every
poll round rather than caching a pointer, so a target reaped mid-wait is simply
"not found" instead of a use-after-free. This is the single discipline that makes
a cross-Proc control surface safe here, and it should not be traded away for the
convenience of a cached pointer.

The debug callbacks take the target's [[lock-proc-threads]] after the pid
match and hold it from the fully-stopped check through every use of the
focus `Thread *` (regs, kregs, the step arm, the kstack walk, `sched`); the
step releases it before `proc_debug_resume`, which takes it itself. The focus
is validated by pointer against the thread list under that lock.
`thread_reap_dead`, which frees an exited thread at its last switch-out
([[inv-i48]]), clears a focus naming that thread in the same hold, so a freed
slot recycled into a new thread of the same Proc never matches a stale focus.

Lock order, all nested *under* `g_proc_table_lock` and all acyclic on the same
ground (each is a leaf; nothing held under it takes the global lock):

- the space's lock (`as->lock`; older prose says `vma_lock`) — the cross-Proc memory
  copy, which only TRIES it under the global lock and waits for it outside (vote 132);
  `maps` renders under it after the walk, nested under nothing
- `dot_lock` — the cwd render
- `env_lock` — the environ render
- each peer's `wait_lock` — the parked-thread scan and the resume wake

`ns_lock` was on this list until 2026-10-19. A Proc can hold it for a whole shed,
about a million steps at `PGRP_MOUNT_CAP`, by repeating an ungated `pivot_root`, and
every CPU queued on the IRQ-masked table lock waited with it (audit round 1 F1). The
mount-list render now runs with no lock held, and `territory_format_ns` asserts IRQs
are enabled.

Per-thread telemetry fields are read with relaxed atomic loads, because the
scheduler mutates a running peer's state and band **lock-free**; a plain read
there would be a C11 data race. The file is scrupulous about this everywhere it
touches a `Thread` — see Caveats for the one field where the same reasoning was
not applied.

The blocking verbs sleep on a **caller-private stack rendez** woken only by its
own deadline, so there is no shared wait structure to get the wake discipline
wrong on; the poll is death-interruptible, so a debugger killed mid-wait unwinds
and its ctl-fd close then resumes the target.

## Invariants enforced

[[inv-i26]] (cross-process control is explicitly two-axis) — enforced here and
nowhere else, by the kill gate, for both `kill`/`killgrp` and `suspend`/`resume`;
its owner axis is the caller itself or `devproc_same_owner`, which never pairs
two none Procs.

[[inv-i39]] (debug authority is namespace-plus-two-axis -- the owner half
capability-COVERED since 2026-09-24, and every image guard JOINED over the
address space's mappers since the same day -- stopped-only, never stranding the
quarry) — this file *is* its enforcement surface: the gate, the
stopped-only conjunction, the SPSR guard, the slot lifetime, and the
resume-*or-terminate*-on-release that discharges NoStrand — an attached target
resumes, a launched `exitkill`-marked one dies with its launcher (die-with-launcher,
above). Modelled by [[spec-debug-stop]]; its composition with the second stop
owner by [[spec-pty-stop]].

**I-16** (the KASLR slide is a secret) — by the kstack raw/symbolic split and kregs'
CAP-tier kernel half.

**I-22** (no identity carries ambient authority) — negatively, and deliberately:
every gate is computed directly rather than through `perm_check`, so no identity
short-circuits and the capability axes stay separable per gate.

[[inv-i1]] — containment is namespace visibility: a Proc that cannot name
`/proc` cannot reach any of this.

## Error paths

An authority refusal answers `-T_E_ACCES` (2026-10-06; ERRORS.md's binding rule
for a permission denial -- before it answered `-1`, which pouch and Go read as
`EPERM`). That covers every refusal site: the I-39 gate, kproc, either seal, the
kill and job gates, the owner-or-hostowner reads and the none wall. Each walk
context carries the refusal as its result and `devproc_walk_fail` passes it on,
so a refusal stays distinguishable from every other failure, which is still the
generic `-1`: a target that is gone or not ALIVE, a target not stopped, a ctl
that does not hold the debug slot, a full breakpoint table, a malformed verb, an
unknown file. A step whose target is gone answers `-T_E_SRCH`. The blocking
verbs return `-1` only when the *caller* was death-interrupted — a target that
exits or releases the slot ends the wait successfully.

A denial formats **nothing** — the gated reads return zero bytes rather than a
truncated render, so there is no partial-disclosure path.

## Performance

The lock hold is the thing being managed throughout, since `g_proc_table_lock`
is global and taken with IRQs off:

- the cross-Proc memory copy is clamped to one page per call; the debugger loops. The
  hold never waits for the target space's lock: a busy one is waited for outside it,
  then the walk repeats, at most eight walks in all
- the environ read is clamped to 8 KiB per call, and short reads are POSIX-legal
- every row-formatting loop commits a row only once it wholly fits, so a walk is
  bounded by the **output buffer** rather than by the number of VMAs or threads.
  A process at the VMA maximum therefore holds `as->lock` for tens of rows, not
  tens of thousands — do not "fix" the truncation by continuing past a full
  buffer without re-deriving that bound.

The pid lookup is a linear walk of the process tree, acceptable while the live
process count is bounded; the general fix is the per-Proc-lock/RCU work on the
performance backlog.

## Prosecution

- **none owns nothing on any owner axis, and the wall is the caller's.** A new
  owner predicate, or a new caller comparing principals directly, must go
  through `devproc_same_owner`; a new per-Proc read path must either sit behind
  an owner-axis predicate or ask `devproc_none_walled`. Keying the wall on the
  target, or the self arm on the principal, is the bug. A new refusal must set
  `-T_E_ACCES`, never `-1`.
- **The four gates must not converge.** Each near-miss is a decision:
  `CAP_DAC_OVERRIDE` on none, `CAP_KILL` on kill only, `CAP_DEBUG` on debug only,
  slot ownership stricter than I-39. Widening any gate to "reuse" another is the
  bug.
- **kproc and NOTRACE are refused before the authority axes**, so no capability
  holder reaches them. A gate that checks capability first is wrong even if it
  reaches the same verdict.
- **The stopped-only predicate must stay a conjunction**, and must keep reading
  `debug_stop_req` alone. Generalizing it to the job-stop flag makes a Ctrl-Z'd
  process debugger-readable. The stop scan that `stop` and `waitstop` wait on
  must read it too: parked threads alone may be a job stop or a birth hold.
- **The park predicate keeps all three terms.** Registration alone is stale
  between a wake and its dispatch, because the waker cannot clear it — only the
  owning thread may, and the death cascade reads it. Dropping the state term
  restores a predicate that reports *parked* about a thread that is about to run.
- **Any new term on a privilege predicate must only narrow.** It may turn a true
  into a false and never the reverse; that is what makes it safe by construction
  instead of by argument, and it is checkable without reasoning about the race.
- **A gate extracted as a pure function needs its own probe, and so does its
  caller.** They are blind to each other in both directions: removing the logic
  fails only the pure assertion, and hardcoding the argument at the call site
  fails only the walk. One probe passing proves nothing about the other layer.
- **Death must keep winning.** The group-exit check inside the fully-stopped
  predicate is what keeps a dying target's EXITING threads out of the register and
  stack readers.
- **An `exitkill`-marked launched target terminates on release, never resumes.**
  Resuming it orphans it to init to run forever (the launched-orphan leak); an
  explicit `detach` must clear the mark first, and the release must disarm the
  target's breakpoints and watchpoints or the orphan re-traps forever.
- **On a held target, `stop` delivers before it clears the hold, and `start`
  and `detach` clear the hold before they resume.** Reverse the conversion and
  the birth park can read neither the hold nor the stop and run the child. The
  implicit release must not clear the hold at all.
- **SPSR must never be written.** Any new register-write path re-inherits this.
- **No Proc pointer may be held across a lock drop.** The re-resolve-by-pid
  discipline is the lifetime argument for the entire file.
- **The close hook must keep running outside `g_proc_table_lock`**, and must keep
  running on every last-ref drop — the attach slot's pointer identity depends on
  the second, and the first is a deadlock if broken.
- **The debug-hw table must stay pre-allocated outside the lock**, with the
  unconsumed spare freed on every path.
- **A new per-pid file needs all four registrations.** The read whitelist is the
  one that fails silently.
- **A new gated file must format nothing on denial.**
- **Every qid decode goes through `devproc_qid_pid` / `devproc_qid_tid`.** A raw
  `path >> 32` reads a tid as a pid on a per-thread object.
- **A per-thread reader whose tid has gone must refuse, never fall back.** The
  focus fallback belongs to the Proc-level file's `-1` only.
- **The listing and the walk share their gate.** A walk gated more loosely than
  the listing is an oracle for the set of tids.
- **A thread object writes only `regs` and `fpregs`.** A new per-thread kind
  that is writable joins that list; a control kind never does.

## Seams

- **The Proc-level register files still name one thread** -- the focus (the
  thread that trapped), else main; the per-thread layer above names the rest.
  The Ambush port reads only the Proc-level files; teaching it the per-thread
  layer is the debugger's change.
- **Single-step resumes the whole process, by design.** Peers run until the
  re-stop; only the named thread is held to one instruction (above).
- **`wait` is level-triggered**: an already-stopped target returns immediately
  rather than delivering one message per stop edge.
- **Deep renders truncate.** `maps` with many regions and `kstack` past 2 KiB
  truncate at a line boundary; the fix is an offset-aware multi-read, which
  `ns` has had since the dynamic mount table made a long listing reachable
  by count (2026-10-19).
- **`cmdline` is a placeholder** that reports a fixed string rather than argv.
- **Proxying `environ` needs a deputy that acts with its client's authority.**
  The gate keys on the *reader*, so a server proxying this file is authorized as
  itself — which cuts both ways, and the dangerous direction is a system-principal
  proxy handing a system Proc's environment to a client of any principal. Until
  the mandate mechanism exists, a proxy must serve only its own peer.
- **`maps` is ambient because nothing in it but a code alias is random.** Every
  other address is an `exec.h` constant, an ELF link address or a first-fit
  placement. A new source of randomness in a user layout has to be weighed here
  in the same chunk, as B-2b's random code aliases were (below).
- **A truncated `maps` shows a reader without debug authority no code rows at
  all.** A listing the buffer cut short cannot say which aliases lie below the
  cut, so it prints none of them; the owner still sees them in place.

## Caveats

- **A cross-Proc reader can observe a torn process name.** See
  [[seam-proc-name-torn-read]]. Memory-safe by an unstated bound, cosmetic in
  effect, but a genuine data race that the surrounding code's own atomic
  discipline would otherwise have caught.
- **The `exe` clamp is inert today, and kept.** The read buffer (2 KiB)
  outgrows any path (1 KiB), so the clamp cuts nothing; it is the defence for
  the day either bound moves, and its comment now says so rather than
  describing an overflow past a 512-byte buffer the code no longer has.
- **`ctl` reads are self-scoped by content, not by a gate.** A cross-Proc read
  returns zero bytes because the only readable content is the reader's own
  hardware-verify result. There is no authority check on that path; the emptiness
  is the containment.
- **The hardware-verify verb is boot-window-only.** It uses a single global slot
  whose interception keys on an address match rather than on the arming process,
  so post-boot it is refused outright rather than gated.

## Provenance

[[chg-2026-08-02-introspection-sweep]], [[chg-2026-08-16-devproc-park-predicate]] · [[chg-2026-09-06-devproc-atomic-cdebugowner]] · [[chg-2026-09-06-debug-fs-doc-absorb]] (the die-with-launcher exitkill release, folded at the 134-debug-fs absorption) · [[chg-2026-10-06-cpu-time-gate]] · thread-model C7 (2026-10-29: the per-thread
layer, `step <tid>`, readdir; operator votes no per-thread ctl, readdir in C7,
`..` from a pid file to its pid directory; Fable r1 F2's departed-thread and
forged-ctl legs).

## The ctl `kill` forces a final close already under way (2026-10-07)

The `kill` verb terminates through `proc_group_kill` instead of
`proc_group_terminate(target, NOTE_SIG_KILL, "killed")`. The termination is the same; the
difference is a target already terminating: there the kill sets
`PROC_FLAG_EXIT_CLOSE_FORCED` before its death wake, so a final close waiting
on a 9P server stops waiting and hands the rest to the closer (ARCH 7.9.1 part
B, [[sub-kernel-death]]). The debugger-exited and launcher-exited (`exitkill`)
terminations keep the wrapper: only an explicit kill forces, except in a confined
target, where they force too ([[sub-kernel-death]]).

## `maps` withholds where the code aliases lie (2026-10-07; B-2b audit F2)

B-2b places every alias of a code region -- writer, exec, sealed -- at its own
random address, so the writer's address is a secret and `maps`, ambient to every
Proc, would hand it out ([[dec-2026-10-07-maps-code-redaction]]).
`devproc_maps_code_visible_locked` decides who may see it: the target itself, or a
reader with debug authority over it (the I-39 predicate, image join included). The
reflexive case is written out because I-39 refuses a NOTRACE Proc even to itself,
and a Proc reading its own layout tells no one else anything.

`format_maps_in(as, show_code, ...)` prints the table exactly as before when it may.
Otherwise a code row takes no buffer during the walk: it is counted by permission
class (r, w, x and the share flag, `maps_class`) and printed after the walk as
`0x0-0x0 <perms> 0x0 code - -`, grouped by class. Each such row is a function of
its class alone, so the listing holds the same bytes whichever addresses the
aliases drew. Its place is never its address order, which would say which
mappings an alias lies between and which alias of a region is the lower.

Two rules keep a truncated listing from placing the aliases. The zeroed rows are
printed only when the walk reached the end of the list, because a listing cut at
some address would otherwise say which aliases lie below the cut. And a withheld
row is counted against a budget of as many zeroed rows as the buffer holds, which
keeps the lock hold bounded by the buffer, at most twice over. Running out of
budget stops the walk; that is the one place left where the aliases' positions
can show. It takes more code aliases below the last printed row than the buffer
holds rows, and such an address space prints no code rows. When the zeroed rows
do not fit after a complete walk, whole rows are dropped from the end to make
room: how much is dropped depends on the count alone.

Witnesses: `devproc.maps_code_visible` (the predicate's axes, the NOTRACE self
case against I-39's own refusal as control), `devproc.maps_code_redacted` (owner
sees every alias's address; a foreign reader sees none, gets one zeroed row per
alias after an anon page at the window's top, in class order, and the SAME bytes
after the region is recreated at new addresses while the owner's listing
changes), `devproc.maps_code_truncated` (a cluster of rows above the aliases
truncates both listings; the owner sees both aliases below the cut, the foreign
reader no code row).

**Round 2 (2026-10-07).** Two silent failures now extinct: the probe that
measures a zeroed row, if the row ever outgrows it (every reader's listing would
otherwise empty quietly), and the trim loop, if it runs out of rows (what a
broken budget looks like; it would otherwise scan below the buffer). And the
cover sees an orphaned region: since 2026-10-08 the image join weighs the
space's record of every holder that has left it ([[sub-kernel-proc]]; it replaced
round 2's count of code aliases), so an RFMEM child that kept its creator's
aliases, device windows or sealed bytes is not covered by an owner the creator's
caps would not let in, and its creator's seals still hold. That is also what bounds the diorama, which reads
every pid's `maps` as itself for clients of any principal: holding no
elevation-only cap, it is shown every foreign code row zeroed, and it checks
that before it serves ([[sub-diorama]]). The two end-to-end witnesses above now
read with `CAP_JIT` held, the target a live holder. New witnesses:
`devproc.maps_code_trimmed` (fifty anon rows leave 13 bytes; the foreign listing
drops the top two whole and carries all three zeroed rows),
`devproc.maps_code_budget_stop` (one alias more than the budget of 77 zeroed
rows, all below the top row, the count derived from the row's length: the foreign
reader gets the header alone, the owner a listing cut among the aliases),
`devproc.debug_cover_weighs_departed` (the orphan of an unlinked creator: admitted
before the creator leaves, refused after it and still after the aliases are
destroyed, admitted to a `CAP_JIT` caller), `devproc.seal_outlives_its_holder`
(a sealed parent's orphan: `maps` EACCES and control refused after the parent is
freed; an unsealed parent's orphan reads and is controlled),
`devproc.taint_outlives_its_holder` (a directly tainted creator's orphan is refused
the legate stamp; an untainted one's elevates), `devproc.zombie_records_departure`
(a `CAP_ALL` child through the real `rfork` + `proc_seal` + `exits`: the record
holds its caps and NODUMP while it is an unreaped zombie, and the sharer's `maps`
read sealed after the reap) and `devproc.exec_records_departure` (the child seals
NOTRACE and runs `proc_exec_replace` on itself; only the swap writes the old
space's record).

**A residual this section does not close.** `status` prints `tables:` (and
`pages:`, which includes them), and the `/ctl/procs` table carries the same
count, ambient to every reader. A page table is allocated per 512 GiB, 1 GiB
and 2 MiB of address space actually mapped, so the count tells a reader how
many of those spans the aliases occupy -- whether two aliases, or an alias and
another mapping, share one -- and never where a span lies. The one case that
places an alias is a shared top-level table with the low mappings below the
window: an alias in the window's first 508 GiB (about 0.8% of placements)
saves a table, and that says which 512 GiB it is in, about 7 of its 34 bits.
Linux's world-readable `VmPTE` is the same channel. Stated rather than closed
(B-2b audit r2, self-found SF-1).

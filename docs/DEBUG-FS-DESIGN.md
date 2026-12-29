# DEBUG-FS-DESIGN — the kernel debug surface (Go IDE Stage 8a-8b)

**Status: 8a AS-BUILT (8a-1 + 8a-2 landed + audited, 2026-07-15). §5b (Stage 8b)
DESIGN ratified 2026-07-16, user-voted — scripture, no code yet. §5f (the birth
hold, the launch-race closure) designed 2026-09-29, operator-voted. §5g (the
stay-stopped rule) designed 2026-09-30, operator-voted.** This is the
Stage 8a-8b focused design pass mandated by `docs/GO-IDE-DESIGN.md §8` ("each
kernel sub-stage opens with its own focused design pass + audit — it is a new
privilege surface"). It designs the kernel half of the cross-boundary debugger:
the `/proc/<pid>` debug filesystem, the stop/continue/single-step state machine,
cross-Proc memory + register access, the unified user->kernel stack walk (§4.6 +
the Stage-8b settled-thread inspect §5b), arm64 hardware breakpoints/watchpoints,
and the debug-authority invariant **I-39**. It is prose- and spec-validated (per the
2026-05-23 suspension, with spec-first RE-ENABLED for the stop/step state
machine — a race-bearing wait/wake surface on the death-path lineage).

The userspace half (the `dlv` `proc_thylacine` backend, `gopls`, the Nora plugin
architecture, the Kaua debug UI) is Stages 8c-8f and is NOT designed here; this
doc defines exactly the kernel primitives those layers drive.

---

## 1. The four ratified decisions (2026-07-14 user vote)

1. **`CAP_DEBUG` is a clearance-grantable, elevation-only capability.** Bit
   `1<<10`, added to `CAP_ELEVATION_ONLY` (so `rfork` strips it from every child)
   and `CAP_GRANTABLE_CLEARANCE` (so it flows through the existing 32-byte
   corvus-gated clearance grant -> legate machinery, scope- and time-bounded).
   THREE header edits, ZERO new `devcap.c` code (§7.1).
2. **The stop is handle-lifetime-tied.** "Attached/stopped" is owned by the open
   debug ctl fd; its close — including debugger death, which closes handles at
   exit via #68/#926 — resumes and detaches the target. One debugger per target
   (the Plan 9 `Einuse` shape, realized on our handle table). Strand-freedom is
   structural, not a bolted-on reaper (§7.2).
3. **Spec-first is RE-ENABLED for the stop/continue/step state machine.**
   `specs/debug_stop.tla` is written model-first, TLC-green with buggy cfgs,
   BEFORE the 8a-1 impl (§6). The precedent is `death_wake` / `loom` / `asid` /
   `allowance` — each re-enabled because the tests are structurally blind to the
   SMP wait/wake race the model catches. This surface sits on the most bug-prone
   lineage in the tree (#788/#806/#860/#809/#811/#68).
4. **8a splits into two tiers.** **8a-1** (software checkpoint): the debug-fs +
   the I-39 gate + stop-at-checkpoint + cross-Proc mem/regs + the unified stack
   walk — a working inspector with ZERO debug-register code, landed and audited
   first. **8a-2** (arm64 HW debug): breakpoints/watchpoints/single-step + the
   EC-routing + the step-over-breakpoint dance + per-thread register install,
   gated behind the audited checkpoint tier and the empirical HVF verify.

---

## 2. Feasibility — the ground-truth verdict

Four parallel ground-truth passes (devproc+caps; thread-lifecycle+stop; symtab+EC
routing; arm64-recipe+QEMU/HVF) establish the surface is buildable on this dev
loop with no blockers:

- **The dev loop exercises the whole thing.** Guest self-hosted EL0 debugging
  WORKS under macOS HVF (QEMU >= 8.2): QEMU applies the *guest's*
  `DBGBVR/DBGBCR` to real hardware and calls
  `hv_vcpu_set_trap_debug_exceptions(false)` whenever no external gdb is attached
  to QEMU's own gdbstub — which is exactly the Thylacine dev loop. TCG fully
  emulates guest-programmed bp/wp/single-step (EC 0x30/0x32/0x34 to guest EL1)
  and is the mature, host-independent fallback. The single constraint (guest
  HW-debug XOR external-gdb-on-QEMU-using-HW-breakpoints — they contend for one
  physical register set) never bites our workflow. **8a-2 must still verify HVF
  empirically on the dev host before shipping** (HVF debug is young; QEMU >= 8.2
  required).
- **The arm64 model needs no exotic state to debug EL0 from EL1.** `KDE` is NOT
  needed (it enables only same-EL debug exceptions); `PSTATE.D` masks only
  same-EL debug exceptions, so debugging EL0 requires ZERO `PSTATE.D`
  manipulation. Requirements: `MDSCR_EL1.MDE=1` (HW bp/wp) and the SS machine
  (step); clear the OS Lock at boot. (`KDE`+`PSTATE.D=0` matter only for the
  EL1-self-debug ambition, a deferred stretch — §9.)
- **Stage 8b is mostly refactor-and-expose.** The Halls fp-chain walker is pure
  given a `ctx` + kstack bounds (it reads kernel VAs through TTBR1, so any
  thread's kstack is walkable from any CPU); it needs its `static` primitives
  exposed, explicit `[lo,hi)` bounds instead of the `fp+512KiB` dying-machine
  heuristic, and a bypass of the `halls_frame_is_live` gate (purpose-built to
  reject other-stack frames). Kernel DWARF already ships in the host
  `build/kernel/thylacine.elf` (the on-target flat `.bin` carries only the
  2828-symbol HX-2 symtab); userspace Rust/C binaries already ship
  `.debug_info + .symtab` in the ramfs; Go keeps arm64 frame pointers, so
  goroutine stacks walk with the same logic.
- **The kernel stop is one clean insertion.** A stopped thread parks at the
  EL0-return tail — the only zero-lock, `preempt_count==0`, clean-saved-frame
  point — and prior scaffolding already anticipated this (`SYS_SET_TRACEABLE` +
  `PROC_FLAG_NOTRACE`; the `EC_BRK` handler's "Debuggers attaching at EL0 are a
  Phase 5+ concern" note).

---

## 3. Invariant I-39 — debug authority bounded

> **I-39 (debug authority bounded, never bypasses memory-safety).** A Proc may
> debug a target iff it can *name* `/proc/<pid>` in its namespace AND passes the
> two-axis gate (**owner-covers-target** — same `principal_id` on the `0600` ctl,
> never `PRINCIPAL_NONE`, which owns no Proc but itself (IDENTITY-DESIGN's reserved
> ids; Plan 9's `nonone`, operator vote 2026-10-06), **AND** the target's capability
> set a subset of the caller's — **OR** the
> capability axis `CAP_HOSTOWNER`/`CAP_DEBUG`), the I-26-analog (owner OR the host
> owner OR the domain cap, as the kill gate is owner OR
> `CAP_HOSTOWNER`/`CAP_KILL`) **with the owner axis narrowed by the
> capability-cover rule of §3.1 — debug is the one axis where same-principal is
> necessary but not sufficient — and by the account rule of §3.5: the target is
> charged to the caller's memory account or to one below it.** `CAP_HOSTOWNER` is a
> debug axis (the Plan 9 "eve"
> super-user shape; the host owner already kills/chowns/DAC-overrides any target,
> and debug is strictly less invasive than kill — user-voted 2026-07-15);
> `CAP_DEBUG` is the clearance-grantable cross-identity axis for a non-hostowner
> debugger; `CAP_DAC_OVERRIDE` is deliberately NOT a debug axis (fs-admin stays
> orthogonal to debug, as it is to kill). The debug surface confers no authority
> beyond that gate. Register/memory reads AND writes are permitted only on a **stopped**
> target (a running target's mem/regs are refused). No debug operation (a) writes
> executable text (I-12 W^X holds — breakpoints are hardware, never a software
> `BRK` patched into text), (b) corrupts the shared REVENANT Image cache (I-36
> holds — the same reason), or (c) reads/writes memory outside the target's own
> address space (the cross-Proc walk resolves strictly through the *target's*
> `pgtable_root`, bounded by the target's VMA list). A stop is bounded by an
> explicit revocable ownership (the open debug ctl fd): a debugger's death or
> detach provably resumes the target — no debugger can strand its quarry.
> `kproc` (pid 0) is never debuggable; a Proc's own session/console-owner and
> `PROC_FLAG_NOTRACE` policy seams are honored.

Enforcement: the two-axis gate at each debug read/write site (the
`devctl_kernel_base_readable` pattern — atomic-load `caller->caps`, check owner
OR `CAP_HOSTOWNER`/`CAP_DEBUG`, NULL->deny); every `/proc` authority refusal --
this gate, kproc, either seal, the I-26 kill gate, the owner-or-hostowner reads and
the none wall -- answers `EACCES`, as `/ctl/kernel-base` and `/ctl/kstack` do, ERRORS.md's binding rule for a permission denial
(2026-10-06; it answered a bare -1 before, which Go read as `EPERM` and pouch as `EIO`), while
a target that is gone, not ALIVE, not stopped, or held by another ctl stays the
generic -1, and a `mem` copy that found the target space's lock busy on all eight
tries (3.2) answers `EBUSY` (operator vote 134); the stopped-only guard on mem/reg access; HW
breakpoints (never software `BRK`) preserving I-12/I-36; the cross-Proc VA->PA
walk confined to the target `pgtable_root` under the target space's lock (only
tried inside the table-lock hold, 3.2); the
handle-lifetime-tied stop ownership. Validation: `specs/debug_stop.tla` (the
stop/continue/step SM) + prose in this doc + ARCH §28 + the focused 8a audits +
the SMP gate.

I-39 is the I-26 (cross-Proc kill) analog for the read/write/control axis, and
composes — adds no bypass to — I-1 (namespace containment), I-12 (W^X), I-13
(kernel/user isolation), I-22 (no ambient super-authority; `CAP_DEBUG` is
elevation-only, never an identity), I-36 (the Image cache), and the #811/#68
death-path invariants (§8).

### 3.1 The capability-cover rule (operator-voted 2026-09-24)

> **The owner axis admits only when the caller's authority COVERS the target's:**
> `(target->caps & ~caller->caps) == 0`. A same-principal caller that does *not*
> cover the target needs `CAP_DEBUG`/`CAP_HOSTOWNER` like any stranger. `kproc`
> and the `PROC_FLAG_NOTRACE` seam are still refused ahead of every axis.

**Why same-principal was never sufficient.** A debug attach is *total control* of
the target — its memory, its registers, its execution. So the gate must answer a
capability question, not only an identity one: **debugging must not hand a caller
authority it does not already hold.** Identity cannot separate the two parties
here, because elevation in Thylacine deliberately does *not* change identity
(IMPERIUM-DESIGN §11.6 / I-22: "the durable identity is unchanged; the sub-shell
is the same principal"). Concretely, before this rule:

- an **unelevated** shell of user U passed the owner axis against U's own
  **imperium-elevated sub-shell**, and against every member of a **propagating
  legate scope** (which hold the flowed `CAP_CHOWN`/`CAP_DAC_OVERRIDE`/`CAP_KILL`
  class), and could attach and drive it. That borrows a **trusted-path**
  elevation (I-25/I-27) from a process that never went through the trusted path —
  the SAK confer is bypassed by debugging its result.
- the same route is the general form of the (U) F1 side door, which
  `SPAWN_PERM_SEAL` closed for login's home proxy alone: a capability
  (`CAP_TCB_DIAL`) is worthless if a peer *sharing the principal* can puppet the
  holder. F1 sealed one asset; this rule generalises the answer **along the
  capability axis** — see the third bullet below for the axes it does not reach.

**What this rule does NOT close, stated so the next reader does not over-trust it**
(audit 2026-09-24, findings F1 and F8; the third bullet self-found at the close):

- ~~**The pre-elevation window.**~~ **CLOSED 2026-09-24 (the image-join chunk;
  §3.3).** Cover was evaluated at the instant of the call and nothing recorded that
  a target *had been* debugged, so a same-principal peer of EQUAL authority could
  attach to `/bin/imperium` *before* it redeemed — at that moment its caps are a
  subset of the peer's, so cover admits — stop it on the deferred SAK reply, write
  its memory, and detach; the redeem then returned through the injected control
  flow holding the clearance. `PROC_FLAG_DEBUG_TAINTED` is the missing half of
  Linux's model and now refuses exactly that, at both `cap_redeem_grant_for_writer`
  and `proc_become_legate`. The trusted panel's correct-pid display remains
  load-bearing, but it is no longer the *only* defense inside the window.
- **Disclosure through identity-only surfaces.** `environ` gates on
  owner-or-`CAP_HOSTOWNER` (`devproc_extract_authorized`), `sched` and `imperium` on
  the same two axes (`devproc_owner_or_hostowner`), and `cmdline`, `ns`, `exe`,
  `cwd` and `maps` are mode 0444 — none of them weighs caps, except that `maps`
  prints a code row's addresses only for the target itself or a reader that
  passes the debug gate (B-2b, `JIT-ON-WX-DESIGN.md` item 3). So an unelevated peer
  still READS an elevated same-principal target — `environ` being the one that
  matters, since it is where secrets live by convention. This rule governs
  *control*, not *disclosure*; disclosure is the seal's axis, and 3.2 below says
  which of those files the seal reaches: the image files, and deliberately **not**
  `sched` or `imperium`. What remains open is the other half: an **unsealed**
  elevated target is still readable by an unelevated same-principal peer, because
  the disclosure gate's owner axis carries no cover condition. Linux applies its
  cover check to `/proc` reads as well as to attach; we deliberately have not
  followed it there yet, because losing peer *diagnostics* is a different cost from
  losing peer *control* and no one has weighed it. Tracked separately.
- **Authority that is not a capability.** Cover is a subset test over ONE word,
  and Thylacine carries authority in three other places: the `proc_flags` spawn
  perms (`PROC_FLAG_MAY_POST_SERVICE`, `SESSION_HANGUP`,
  `MAY_RAISE_PAGE_BUDGET`), the I-34 hardware allowance, and the handle table —
  a transport, an endowed fd or a surface share is a handle, never a cap. A
  same-principal peer holding *equal caps* and *fewer perms* therefore covers,
  and debugging hands it the perms. The live instance is the Halcyon session
  compositor: login spawns `/bin/halcyond` with the shell's own `SHELL_CAPS`
  plus `MAY_POST_SERVICE`, halcyond masks its tile children with
  `!CAP_SET_IDENTITY` (which spawn intersects to the same set), so a tile
  program's caps equal the compositor's exactly, and until chunk B it carried no
  seal (it does now — see the census in `caps.h`). This is
  *not* a trusted-path break — the Lictor seat **service** is kernel-sealed at
  its bind, and halcyond is only the untrusted seat client — and it is not a
  regression, since identity alone admitted before this rule. But it means the
  (U) F1 checklist is **not superseded** by cover: a `SPAWN_PERM_*` bit handed
  to a Proc that runs as a user may need `SPAWN_PERM_SEAL` in the same call, because
  cover cannot see the bit that was just granted. The **question** to ask at each such
  grant is stated at `CAP_TCB_DIAL` in `caps.h` (the authoritative file for the
  capability model): *would puppeting the holder give a same-principal peer authority
  it cannot otherwise obtain?* If yes, the grant and the seal are one step.

  It is a question and not a mechanical rule, and that correction was earned: an
  earlier draft of this bullet asserted the rule as universal and claimed "both of
  login's spawn sites" obeyed it. **There are three**, and the third — the session
  shell at `main.rs:1341`, holding `CONSOLE_OWNER | SESSION_HANGUP` — is deliberately
  unsealed, because neither bit is onward-conferrable by `ut` and a peer can already
  end the session by killing it, so sealing would make the user's own shell
  undebuggable and buy nothing. A rule generalised from two examples, with its census
  taken from memory rather than from a grep, was false on the day it landed. The
  compositor and the home proxy are sealed; `caps.h` carries all three answers.

  What is still missing is a *guard*: nothing fails the build if a future site answers
  the question wrongly or never asks it, and the two candidate enforcement points (a
  source check over the spawn builders that flags a site for REVIEW, or a kernel
  refusal when a perm grant coincides with a non-TCB identity) are tracked as their own
  question, since the kernel one is a spawn-ABI change.

**Prior art.** Linux's `cap_ptrace_access_check` refuses when the tracee's
permitted set is not a subset of the tracer's, unless the tracer holds
`CAP_SYS_PTRACE`; FreeBSD's `p_candebug` layers credential checks on the same
idea. In capability terms it is the no-amplification-through-control rule: a
controller may never exceed its own authority by controlling something stronger.

**What does NOT regress, and why.** Fork-grantable caps only ever *shrink*
(I-2, "growth only via the `cap` device"), so a child's set is always a subset of
its spawner's — **a shell can still debug every program it spawns.** The rule can
only bite where the target *gained* authority the caller lacks, which happens
only through the `cap` device or a legate redeem. To debug an elevated process
you either elevate the debugger into the same scope (its caps then cover) or hold
the cross-identity `CAP_DEBUG`. This is the intended shape: debug an elevated
thing from an equally-elevated context.

**This is where debug DIVERGES from the I-26 kill analog.** Kill stays
owner-OR-cap with an unconditional owner axis: killing a more-capable
same-principal target destroys it, and never *uses* its authority. Debug does —
so only debug carries the cover condition. The asymmetry is deliberate, not an
oversight in one of the two gates.

**Scope of the predicate.** One predicate (`devproc_debug_authorized`) gates every
debug surface, so the rule applies uniformly — including the §5b settled-`kstack`
diagnostic read, whose raw-address half is separately `CAP_HOSTOWNER`/`CAP_DEBUG`-only
(§5b.2). An unelevated owner therefore loses the *symbolic* kstack of its own
more-capable sub-shell; forking the predicate per surface would buy that back at
the cost of two authority rules to audit instead of one, which this design
declines.

**Concurrency obligation for the implementation.** Both sides are read
**atomically**: `proc_become_legate` is a cross-thread writer of a running Proc's
`caps`, so a plain load is C11-racy (the RW-5 F2 finding, already applied to the
caller's caps). The target's `principal_id` is read with ACQUIRE for the same
reason (it is `proc_apply_identity`'s RELEASE-published word), and the NOTRACE seam
last, with the two caps loads between them. The seam's *visibility* does not rest on
that order: `proc_seal` stamps NOTRACE under `g_proc_table_lock`, which every caller
of the gate holds (3.2, "by a lock, not by a load order").


### 3.2 The seal's contract: it means "cannot be EXTRACTED FROM" (2026-09-24)

> **`PROC_FLAG_NOTRACE` forbids CONTROL. `PROC_FLAG_NODUMP` forbids EXTRACTION.**
> `SPAWN_PERM_SEAL` sets both, so a sealed Proc can be neither driven nor read.
> The extraction half covers every file that hands out something the target
> **holds** — `environ`, `maps`, `ns`, `cwd`, `exe`, `cmdline`, and the read
> direction of `mem`, `regs` and `fpregs` — named by one predicate,
> `devproc_kind_is_image`. It deliberately does **not** cover `status`, `sched` or
> `imperium`, which are the kernel's record *about* a Proc rather than content *of*
> it.

**The question this settles.** The seal was documented as closing the route "a
capability is worthless if a peer *sharing the principal* can debug-drive the
holder", which left a reader unable to tell whether the promise was *cannot be
driven* or *cannot be extracted from*. It is the latter, and the seal's own
construction always said so: `SPAWN_PERM_SEAL` stamps `NODUMP` alongside
`NOTRACE`, and a dump bit is a *disclosure* bit. A sealed Proc whose `environ`
any same-principal peer could read was therefore an inconsistency, not a
boundary — and `environ` is where secrets live by universal convention.

**Why the two bits are not synonyms, and why NODUMP is the one that gates reads.**
This is Linux's split, and it is the right one: there, *dumpability* — not the
ptrace flag — governs `/proc/<pid>/{environ,maps,mem,…}`, because refusing to be
dumped and refusing to be driven are different promises a process may want to
make separately. Reading a Proc's environment *is* extracting a piece of its
image, so it belongs to the dump axis. A useful consequence: before this,
`NODUMP` had no runtime reader but the re-enable refusal in its own setter, so
the bit protected nothing at all; now it has teeth even though v1.0 still has no
core dumps.

**Choosing the BIT was the easy half; choosing the SET was where the first cut went
wrong** (audit 2026-09-24, P2-3), and the correction is the load-bearing part of this
section. The seal was first applied inside `devproc_owner_or_hostowner`, which swept in
everything routed through that predicate. Two errors at once:

- It **missed `maps`**, which is mode `0444` and reached with no gate at all — so a
  sealed Proc's complete VMA table stayed readable by every Proc on the machine: each
  range, its `rwxp`/`s` (where `s` means the backing Burrow is *another* Proc's memory
  mapped cross-Proc — a netd flow ring, a tapestryd weave), the backing type, the file
  `dev:qid`, and the `stack`/`vdso`/`guard` roles. The draft cited a precedent that
  *names* `maps` and then left `maps` open. The old justification for `0444` — that
  `maps` "discloses nothing a peer could not already read" — is **circular** once a
  seal exists, because the seal's whole premise is that this peer must not read this
  target. The canonical victim was the kernel-sealed Lictor seat service, leaking its
  full layout including the `SHARED_IN` private-pixel regions.
- It **wrongly captured `imperium` and `sched`**. Neither is a piece of the image:
  `imperium` is the kernel's own unforgeable statement about a Proc (scope, session,
  flowing set, rods, axe, deadline) and `sched` is scheduler telemetry. "Cannot be
  extracted from" does not reach the kernel's attestation about its subject. And
  sealing them was not merely over-broad but **actively harmful**, because
  `SYS_SET_DUMPABLE(0)` is an ungated one-way self-call: any Proc holding a live
  propagating legate scope could have permanently suppressed the kernel's record of its
  own elevation, with no capability required and no way back. I-25's *enforcement*
  never depended on that file, but its **observability** does, and an audited party
  must not be able to switch off the audit.
- The re-audit found the corrected set **still short** (round 2, P1). `ns` — the
  Proc's entire mount table, mount point and source path for every entry — was `0444`
  and reached with no gate, and the tree's own comments ranked it *above* `maps` in
  what it discloses. `cwd`, `exe` and `cmdline` were the same class. And the read
  direction of `mem`, `regs` and `fpregs` answered to NOTRACE alone, so a Proc that set
  NODUMP by itself refused the host owner a map header while handing a debugger every
  byte of its memory. Each miss had the same cause: a list of files instead of a
  property.

So the rule is: **the seal follows the image, not the ledger** — and the image is
*everything the Proc holds*: its memory and the layout of it, its user register state,
its environment, its namespace, its working directory, the path of the image it runs,
its arguments. The ledger is what the kernel *says about* it — `status`, `sched`,
`imperium` — and the kernel does not keep secrets on a subject's behalf. The control
files (`ctl`, `wait`) and the kernel's own execution state (`kstack`) are neither:
they answer to NOTRACE. `kregs` is in the set: beside the kernel's saved frame it
carries `tpidr_el0`, an EL0 register the Proc holds. The set is one predicate,
`devproc_kind_is_image`, which every read site asks through `devproc_read_sealed` with
the kind it serves, so a file is classified there or not at all — and a new read path
must make the same call (its row in `dump_seal_disclosure` is what catches one that
does not). `name`, the exe path's basename stamped at exec, is ledger: `status`,
`sched` and `/ctl/procs` carry it, as Linux keeps a non-dumpable process's `comm`
public.
(`cmdline` carries no argv yet. Its place in the set seals argv only if argv is rendered
from a per-Proc kernel copy, as `environ` is: argv read off the stack would read through a
vfork child that shares the stack under its own, unsealed Proc, unless `cmdline` also
joins `mem` and `maps` in the image join.)

**Two properties of the enforcement, both deliberate.**

- **Self is exempt, and exempt first.** A Proc reads its own `environ` through this
  same gate — **by its own pid**, because devproc has no `self` entry at all; an
  earlier draft justified the exemption by "it would break `/proc/self`", which named
  a surface this filesystem does not have. The exemption is still right, for the
  reason that survives: sealing a Proc against itself protects nobody, since it
  already holds the secret. The one thing in the tree actually spelled
  `/proc/self/environ` is the diorama's Linux re-presentation, and the exemption does
  **not** reach it — see the residue at the end of this section.
- **Otherwise absolute: `CAP_HOSTOWNER` does not buy through it**, exactly as the
  `NOTRACE` seam refuses debug control to every cap holder including the host
  owner. **This is a deliberate DIVERGENCE from Linux, and the precedent above does
  not extend to it.** Linux is the authority for *which bit* gates disclosure; it is
  not the authority for absoluteness, because there a non-dumpable process's `/proc`
  entries become root-owned and `CAP_SYS_PTRACE` still reads them. We refuse the
  equivalent, for one reason that outranks the convenience: the canonical sealed
  asset is the one the kernel seals itself at the seat bind, whose stated contract is
  that "physical keys/private pixels must never be exposed through a debug attach or
  core dump" — and keys are extracted by *reading*. A seal the host owner can read
  through does not hold that contract, so a host-owner override would make the
  strongest seal in the system weaker than its own documented promise. Thylacine also
  has less to give up than Linux does, because `CAP_HOSTOWNER` is a console-gated
  capability rather than an ambient root identity (I-22).

  **Accepted cost, stated fully.** A sealed Proc yields its image files to nobody but
  itself, the host owner included. And because `SYS_SET_DUMPABLE(0)` is an ungated
  self-call, *any* process may make itself opaque on them — there is no authority
  check to pass. That is accepted because opacity there conveys no authority: a
  process's image is its own data, and hiding it grants nothing it did not already
  have. Every *authority* surface is untouched,
  so the operator keeps the `/ctl/procs` listing, the kill gate (I-26 is a separate
  predicate and weighs no seal), and all observation of external behaviour — and now
  also keeps `sched` and `imperium`, which is the correction above.

  An earlier draft made this same argument while the seal still covered `sched` and
  `imperium`, and said a future reader "should re-test rather than assume" it. The very
  next reader did, and it does not hold for `imperium`: a self-suppressible record of
  one's own elevation is exactly a case where opacity *does* convey something. The
  argument was sound for the image and was being applied to the ledger. If the
  remaining cost is ever found wanting, the narrower fix is to distinguish a
  KERNEL-imposed seal (the seat bind) from a self-imposed one and let the host owner
  through the latter only —
  deliberately not done here, because two classes of seal is more mechanism than the
  problem has so far earned.

**How it is placed.** One predicate, `devproc_kind_is_image`, names the set, and every
read site asks it through `devproc_read_sealed` with the kind it serves — the dispatch,
and each walk with its own read path (`environ`, `mem`, `regs`/`fpregs`/`kregs`,
`kstack`, `wait`). `devproc_read_cb` refuses an image kind on the seal **before any
formatter runs**, so `cmdline`, `ns`, `exe`, `cwd` and `maps` keep their ambient
all-pids visibility for an *unsealed* Proc — this section does not withdraw that Plan 9
posture — and hand out nothing for a sealed one. (One later carve-out: since the code
aliases are placed at random, `maps` zeroes a code row's addresses for a reader without
debug authority over the target, other than the target itself; `JIT-ON-WX-DESIGN.md` item 3.) `environ`, the one image file with an
owner gate of its own, composes the two in `devproc_extract_authorized`. The mem and
regs paths refuse the read direction. `devproc_owner_or_hostowner` keeps its old
meaning and no seal, and gates `sched` and `imperium`.

**NODUMP alone does not make a Proc safe from a peer that may still DRIVE it.** The
dump seal refuses every *read* of the image, `mem`/`regs`/`fpregs`/`kregs` included; it does
not refuse *control*, which is NOTRACE's. A debugger that may attach, stop and write
registers can make the Proc disclose itself, so a Proc guarding a secret sets both
bits — which `SPAWN_PERM_SEAL`, the seat bind and both live `SYS_SET_DUMPABLE(0)`
callers (corvus, login) all do.

**A read sees a Proc wholly sealed or wholly not — by a lock, not by a load order.**
The first correction made the ordering structural by *composition*: the authority
predicate ACQUIRE-loaded the target's `principal_id` before the seal was tested,
pairing with `proc_apply_identity`'s RELEASE. The re-audit showed that guarantee was
conditional (round 2, F5). An acquire load orders only against the release store it
reads *from*, so it held only for a reader admitted **because** it saw the new
principal — not for a spawn that changes no identity, which publishes nothing to pair
with, and not for a `CAP_HOSTOWNER` reader, whose admission never consulted the
identity at all. So the ordering is no longer derived. `proc_seal` is the **only**
writer of both bits and stamps them under `g_proc_table_lock`; every `/proc` reader
that tests them runs under that same lock (`proc_for_each`) and renders there too --
except `ns` and `maps`, which render after the lock drops (a namespace shed, or a
walk of a space's list, can hold the lock the render needs for long) and then
ask their admission again under the lock, refusing what they rendered if a seal landed
meanwhile (`maps` holds its space by a lifetime pin taken under the lock). `mem`
copies inside the hold that admitted it, but that hold never *waits* for the target
space's lock, which a sharing sibling's call can hold for a walk of its whole list: when the
lock is busy, `mem` pins the space, drops the hold without copying, waits for the
space's lock outside with interrupts on, and then runs the resolve, the gates and the
copy again from the start -- a resume, a death or a seal in the gap is judged afresh --
up to eight tries (operator vote 132, 2026-11-15), and then it answers `EBUSY`
(operator vote 134, 2026-11-16), never the generic -1, so a debugger can tell a busy
lock from a target that resumed or died. Any holder can cause that answer, not only a
sibling: a `maps` reader, which anyone may run against an unsealed target, renders
under the same lock, and the lock is not fair, so readers that keep it busy can use
up the eight tries (audit round 40 F5). The target was found stopped on every try,
and a retry may succeed. Linux and 9front sleep on the lock instead and never give
this answer. A
read therefore happens entirely before a seal or entirely after it, whichever axis
admitted the reader — including against a Proc that seals *itself* and then loads a
secret. `SPAWN_PERM_SEAL`'s two bits land in one critical section, so no reader ever
sees half a seal. The acquire loads of `principal_id` remain, for C11 race-freedom
only. The planned `/proc/<pid>/fd/` inherits all of this by testing the seal under the
same lock, which is the only thing it has to remember.

**What the seal does not follow: spawn copies the environment, and the seal is not
copied with it.** `rfork` deep-copies the parent's environment into every child
(`env_clone_into`), while `proc_flags` never inherit. So a sealed parent's environment
is readable through any child it spawns *unsealed* — login seals itself and then
spawns the session shell `ut` unsealed, so `ut`'s `environ` is login's. And a child
spawned *with* `SPAWN_PERM_SEAL` is visible in `/proc` from the moment `rfork` links it
until its thunk stamps the seal, a window in which its parent-copied image reads as
unsealed. The seal refuses its Proc's image being **read**; it does not follow the
image when spawn **copies** it. No secret travels that path today, but the path is in use:
login seeds six variables into its own environment before it spawns the session
shell — `HOME`, `USER`, `PATH`, `GIT_EXEC_PATH`, `GIT_CONFIG_SYSTEM` and
`OPENSSL_armcap`, all plain values (`seed_session_env`, `usr/login/src/main.rs`) — and
every session child inherits a copy that reads on its own owner axis. Login's secrets
are in memory, under NOTRACE. The guard is the comment on that key list: no
credential, token or key may enter it, because the seal does not follow the copy.
Whoever puts one in a sealed Proc's environment must know. Stamping the seal *before* `rfork` links the child is the
mechanism decision A (the seal crossing `fork`) needs anyway, and it would close the
window for `SPAWN_PERM_SEAL` children.

**What 3.2 does NOT close.** The disclosure gate's owner axis still carries no
capability-cover condition, so an **unsealed** elevated target remains readable
by an unelevated same-principal peer — its `imperium` file even enumerates the
caps it holds. That is the disclosure twin of 3.1 and is tracked as its own
question, not folded in here: cover exists to stop amplification *through
control*, and a read amplifies nothing, so the argument for it on this axis has
to be made on secrecy grounds and its cost (peers lose diagnostics on each other)
weighed on its own.

**And the exemption does not reach through a DEPUTY, which silently empties the one
`/proc/self/environ` that exists.** The exemption is `caller == target`, pointer
identity, and devproc's own proxy note is explicit that this family of gates "keys on
the READER, so a 9P server proxying this file for a client is authorized as ITSELF, not
as its client". The diorama re-presents a Linux `/proc/self/environ` by reading its
*peer's* file, so it arrives here as a cross-Proc read: `caller != target`, the seal
fires, and the diorama renders an EMPTY environment — a denial its own code notes is
"indistinguishable from an empty environment". So a sealed Linux-phenotype service would
lose its own `/proc/self/environ` with no error to observe. The same applies to
`/proc/self/maps`, which the diorama proxies the same way and which this section newly
seals — and the diorama's own header states the posture it relies on, "any Proc can read
any Proc's status/exe/cwd/maps", which is now true of `status` always and of the other
three only for an *unsealed* Proc.

Refusing is nonetheless *correct*: a deputy that could read a sealed principal's
environment on the principal's say-so would itself be the authority leak that proxy note
warns about. The loss is functionality, not security, and the real answer is MANDATE
(I-35, a deputy acting with its client's authority), reserved and unbuilt — the proxy
note already says so for the pre-existing both-ways version of this problem, and this is
that problem wearing the seal. Currently unreachable, with both triggers named:
`PR_SET_DUMPABLE` is not implemented in the vivarium, and no phenotype process is
spawned with `SPAWN_PERM_SEAL`. It goes live the moment either changes, and whoever
implements the first of them should read this paragraph. The diorama's view of OTHER
sealed Procs is live today: a Linux program in a vivarium container reading
`/proc/<corvus pid>/exe` (or `cmdline`, `cwd`, `maps`) gets an empty file where Linux
answers `EACCES` for a non-dumpable target — the refusal holds, its errno does not
(tracked). Its `status` takes `Name:` from the native ledger `name:` line, so a sealed
Proc is not nameless there.

**What the seal still owns.** `SPAWN_PERM_SEAL` (NOTRACE + NODUMP) is *not*
made redundant: it protects secrets an **equal-authority** peer must not read —
seat key material, a proxy's keys — exactly the case the cover rule admits.

**And it does NOT narrow the "does the seal cross `fork`" question (§F2/decision
A).** An earlier draft of this section claimed it did, on the premise that a forked
child inherits its parent's caps. That premise is **false for the default path**,
and the kernel says so at `kernel/proc.c:1879` — "Native fork keeps `CAP_NONE`
(Thylacine's stronger fork-zeros-caps default) via `rfork_forked`". Only the
phenotype clone path (`rfork_forked_with_caps`, `PHENO_LINUX`) inherits caps. So a
**native** forked child of a sealed Proc holds caps 0, which every same-principal
peer trivially covers, while still holding the parent's inherited *handles* — a
transport is a handle, not a capability. The cover rule therefore does **nothing**
for that child, and the seal is the only mechanism that could. Decision A is
load-bearing, not residual. (Corrected 2026-09-24, audit F3.)

---

### 3.3 The image join, and the debug taint (2026-09-24)

> **Every guard on a Proc's IMAGE is evaluated over the whole set of Procs that
> MAP that image, or ever have.** Cover must cover every mapper; `NOTRACE` on any
> mapper refuses; `NODUMP` on any mapper seals `mem` and `maps`; a seal stamps every
> mapper; a holder that leaves the image leaves its caps and its seal and taint
> bits in the image's record, which only exec's fresh space starts without; and a
> Proc whose image was ever under debug control, or that is still shared, never
> gains authority again.

**The defect.** The cover rule, both seal bits and the taint are per-`Proc` facts.
The thing they guard is not: the image — the memory, and the layout of it — lives
in the `AddrSpace`, which `rfork(RFPROC|RFMEM)` SHARES. An elevated parent's vfork
child is born with the elevation-only caps carved away (I-2), so it is a
*lower-authority Proc holding the same bytes*. A peer that merely matches the
child covers it, attaches, and writes the parent's live image; the parent returns
into it out of `vfork_await_release`. No redeem is involved and nothing is
elevated — it is ordinary EL0 reach, and musl's `posix_spawn` creates the shape on
every call (`CLONE_VM|CLONE_VFORK`). The seals failed the same way round: `NOTRACE`
on the parent did not refuse an attach to the unsealed child, and `NODUMP` on the
parent did not refuse reading the child's `mem` or `maps`.

**Why the join is the wall.** `proc_image_join_locked` is evaluated *per operation,
under `g_proc_table_lock`*, which is also the lock `proc_exec_replace` swaps `->as`
under and the lock every debug gate already holds. So it is exact at the instant of
the access, and a fork racing alongside cannot defeat it: a child published after
the check is bounded by the parent the check already weighed (I-2). The fast path
is a sole owner, `addrspace_owner_count <= 1`, asked after the space's record of the
holders that have left it (below; the share family's part, 3.4) -- no other owner, no
walk -- which is the overwhelmingly common case, so a
per-operation join costs nothing in the ordinary one.

**`shared` is "another owner".** It asks whether another Proc could still *use* the
image. A Proc leaves its space at its exit, before it is a ZOMBIE (ARCH 7.9; operator
vote 2026-12-26), and its owner count drops in the `g_proc_table_lock` hold that takes
it out of the traversal, as an exec's does. So no dead Proc is ever a sharer, and a
parent whose vfork child has `_exit`ed or exec'd may elevate from the moment it runs
again. Until then a dead child kept its reference to the reap, and the traversal had to
count the zombies it saw and subtract them.

**A Proc that has left its own image still answers for it.** Between the leaving and the
ZOMBIE the Proc is ALIVE with no address space, and its last thread can still park for a
debugger in a wait of its last drops. There is no memory to read, but the thread's
registers came out of that image. So the leaving stores what the join says of the image
at that moment: the caps in `Proc.left_caps`, which is what the join answers from then
on, and the seals and the taint on the Proc's own word.

**The traversal is iterative, deliberately.** `proc_for_each_walk` descends one C
frame per tree level, and the join runs *inside* a walk already doing that, so a
recursive join would put two full-depth recursions on one 16 KiB kernel stack.
Nothing bounds proc-tree *depth* — `PROC_CHILD_MAX` caps breadth — and the path is
unprivileged-reachable, since `maps` is mode 0444 and its read asks the seal, which
asks the join. The sibling and parent links already encode the return path, so the
same traversal costs O(1) stack.

**The taint is monotone in every direction, and each direction is necessary.** It
crosses **fork** because the child's memory *is* the debugged memory. It survives
**exec** because the attacker that owned the Proc chose what it execs, with what
argv, environment and descriptors — so a fresh image under an attacker-chosen exec
is not a fresh start. Drop either and the attack simply spawns a clean elevator
instead of using the dirty one.

**The cost, stated plainly.** A Proc that is *legitimately* debugged can never
elevate afterwards, and neither can anything it forks. Debug a shell once and
`imperium` is refused for the rest of that shell's life. That is the intended
promise — if a peer can drive your shell it can drive your elevation, so the two
must not both be available — but it is a real behavioural change, and an operator
who debugs a login shell will meet it. The escape is to start a fresh shell, not a
flag: a switch that cleared the taint would be the bypass.

**Only the taint crosses fork; the seals deliberately do not, in either shape.**
Under `RFMEM` the child maps the sealed bytes, so inheriting looks right — but the
join already refuses every attach to it and every `mem`/`maps` read of it, by
reading the parent's bit at the moment of the access while the parent holds the
image (including for a child that was still mid-`rfork` when the parent sealed,
which the stamp's traversal cannot see), and the image's record once the parent
has left it (below; until 2026-10-08 nothing carried the bit past the parent's
reap). Inheriting as well would buy nothing and cost something real: the bit is
one-way, so it would outlive the sharing and leave the child permanently
undebuggable after it execs onto an image the seal was never about. For a COW
fork the child gets a private *copy*, and whether a copy of a secret is itself
secret is **decision A** — still open, and inheriting here would settle it by
accident. The taint is the opposite case and must cross: after the child execs
there is no sharing left for the join to read, so only a copied bit still carries
the history.

**The image records every holder that has left it (operator vote 2026-10-08,
`dec-2026-10-08-image-holder-record`).** Authority over an image does not end with
the Proc that held it. An `RFMEM` child, carved below its parent (I-2), keeps the
parent's image after the parent is reaped, and from then on no mapper's word names
what the parent held. Three things leaked that way: a code region, which is
`CAP_JIT`'s authority (B-2b audit r2 closed that one alone, by counting code
aliases); an MMIO, DMA or PCI BAR window, which is the I-34 allowance's (B-2b audit
r3 F3: L-3 keeps a shared space's device mapped for the surviving sharer, so a
capless same-principal peer covered the child and wrote the device through its
`mem` -- as the audit reasoned it; since 2026-11-10 `mem` refuses a device window
outright, and before that the write ended the kernel on the emulated machine
rather than reaching the device, so the cover rule is now the second guard on
that path and the only one on a DMA window, which is RAM); and a seal, since seals do not cross fork while the secret the seal kept is
still in the shared bytes. So the `AddrSpace` keeps `caps_ever`, the OR of the caps
of every holder that has left it, and `guards_ever`, the OR of those holders'
`NODUMP`, `NOTRACE` and `DEBUG_TAINTED` bits, and the join ORs both in, sole mapper
or not. Live holders are the walk; holders that have left are
the record; the union is every Proc that has ever held the image.

A holder leaves at exactly three points, and each records: its exit and its exec onto
a fresh space (both `proc_leave_space_locked`), and `proc_free`. Only the first two carry a production departure: every
`proc_free` that does not follow a reap frees a Proc that was never published (the
`proc_alloc_in` and `rfork` rollbacks, whose caps are the parent's or none), so the
third repeats an OR, or records a unit fixture's unlinked Proc. The first two run
under `g_proc_table_lock`, the lock every join reads the record under, so the
record needs no ordering argument of its own; and the
exit records in the hold that takes the Proc out of the walk, which closes the
reap-window miss named below. A live Proc's caps only grow (every write is a
`fetch_or`, and a legate scope ends by tearing its members down, not by clearing
bits), so the caps a holder carries when it leaves are every cap it held.

The record is never cleared: only exec's fresh space starts without one. The
heritage is Linux's dumpability, which belongs to the address-space group rather
than the task: released kernels keep it in `mm->flags` (`MMF_DUMPABLE`), and the
current tree keeps it in a `task_exec_state` that `CLONE_VM` siblings share, a
fork copies and exec replaces; `__ptrace_may_access` refuses a non-dumpable target
without `CAP_SYS_PTRACE`. The record is STRICTER. Linux's bit is a current
setting, not a history: `prctl(PR_SET_DUMPABLE, 1)` raises it again, and
`commit_creds` lowers it whenever the effective or filesystem ids change or the
permitted caps grow. Nothing clears the record here.

The taint rides the record as well, and today it is redundant there: it is
inherited at fork and stamped onto every mapper, so no holder can leave carrying a
taint that a live mapper lacks. It is kept so that the record is the image's whole
guard history, and `devproc.taint_outlives_its_holder` pins its arm. A COW child's space is a new
one, so the record does not cross fork: whether a copy of a secret is itself
secret is still decision A. The record replaced the code-alias count, because a
code region's creator passed the `CAP_JIT` gate and is recorded when it leaves. The
cost, voted: an orphan stays out of a lesser peer's reach for as long as it keeps
the image, even after the aliases or the windows are gone.

**What this does NOT close.**

- **Sealing is image-wide, and `set_dumpable`/`set_traceable` are UNGATED
  self-calls.** So a vfork child that seals itself in its pre-exec window seals
  its *parent* too, permanently and with no capability check anywhere in the path.
  This is a restriction rather than an escalation — no caller gains anything, and
  the affected set is one Proc plus its `RFMEM` descendants — but it is a new,
  silent, unbounded-lifetime effect of an ungated syscall, and it is the price of
  the seal binding every door. A sealed parent also can no longer read its own
  vfork child's `mem`: surprising, harmless.
- **A sealed Proc in the reap window** (unlinked, not yet freed) was missed by the
  traversal, so its bit did not reach a live sharer's gate for those few
  instructions. CLOSED 2026-10-08 by the image's record: the ZOMBIE transition
  writes the bit into the space before any unlink, and the join reads the record
  sole mapper or not.
- **The non-capability authority axes.** The join unions `proc_flags` but reads
  only the seal and taint bits from it, so §3.1's third bullet stands unchanged:
  cover still weighs one `caps` word and not the spawn perms, the I-34 allowance,
  or the handle table. The image's record weighs those only through the caps of
  the Procs that held them: a code region's creator held `CAP_JIT` and an I-34
  window's driver held `CAP_HW_CREATE`, so an orphan stays as far from a capless
  peer as its creator was. Which device an allowance names is still not weighed: a
  peer whose caps cover the driver's covers its orphan, exactly as it covers the
  live driver.

### 3.4 The join across address spaces: shared anonymous memory (operator votes 120 and 122, 2026-11-14)

> **An image whose space maps shared anonymous memory also includes every image of
> its share family: the address spaces that a chain of forks has joined through
> shared anonymous memory. The family keeps one record of the guards of every Proc
> that has held a member image, and the join reads that record.** Cover must cover
> every Proc in the family. `NOTRACE` or `NODUMP` on any of them refuses control or
> extraction. No Proc elevates while its space belongs to a family and maps shared
> anonymous memory.

**The defect (audit round 35 F1).** Section 3.3's join is computed over the Procs
sharing ONE `AddrSpace`. Shared anonymous memory (`MAP_SHARED|MAP_ANONYMOUS`, vote
117) is the first writable memory a fork shares between TWO spaces: the child's
space maps the parent's `BURROW_TYPE_ANON_SHARED` Burrow itself, with no copy. So a
parent holding elevation-only caps forks a child, the I-2 carve strips the child,
and a same-owner debugger that covers only the child writes the parent's bytes
through `/proc/<child>/mem`. The same shape defeats the seals: `NODUMP` on the
parent does not refuse reading the child's `mem`. It also defeats the elevation
refusal: the parent can elevate in place while it still shares the memory, which
is the state the refusal exists to prevent. Linux never meets this, because Linux
elevates by a setuid exec and exec drops every shared mapping. Thylacine elevates
in place, so the mapping survives.

**Why a family, not a record per Burrow (operator vote 122; audit round 36 F1).**
The first build of vote 120 kept the record on each shared Burrow, and the join
found those Burrows by walking the target's mappings under `g_proc_table_lock` with
interrupts off. Round 36 showed that the walk had no practical bound. One shared
mapping and a fork armed it, and the space could then hold `PROC_VMA_MAX` (65,536)
mappings at no page cost. After that, every reader of its `maps` paid two full walks
and each of its forks paid three, all under the global lock. `format_maps` bounds its
own hold by its output buffer for exactly this reason. The operator chose a record
per family instead. It is read in constant time and adds no limit, at the price of
precision described below. The other option, a cap on the shared regions one space
may map, would have kept the per-Burrow record exact but added a new `ENOMEM` to
`mmap`.

**The record.** A `ShareFamily` holds `caps` and `guards` (the `NODUMP`, `NOTRACE`
and `DEBUG_TAINTED` bits). Both are atomics, and nothing clears them. The record
also holds a reference count, one reference per member space. Each `AddrSpace`
carries two fields for it:

- `family` points at the space's family. It is NULL until the space's first share.
- `shared_maps` counts the space's shared anonymous mappings. `vma_insert_in` and
  `vma_remove_in` keep it, under `as->lock`, and they are the only two places a
  mapping is linked or unlinked. The join reads it without that lock.

**Joining a family.** Only a fork maps a shared anonymous Burrow into a second space
(`addrspace_clone`; `burrow_share_into` refuses the type), so only a fork joins one:

- **At the clone.** `addrspace_clone` gives the child's unpublished space the
  parent's family, or a new one when the parent has none.
- **At the publication.** `proc_image_share_fork_locked` runs in the `rfork_internal`
  publication hold, beside the taint inheritance. When the parent's space has no
  family, it links the parent's space to the child's. That write is made under
  `g_proc_table_lock` alone, once, and never undone, so every reader holding that
  lock sees a stable pointer. Two readers do not hold it, and both are sound on
  either value. A concurrent clone that reads NULL gives its child a new family,
  which its own publication moves onto the parent's (the rival arm below). An unmap
  fold that reads NULL folds nothing, and loses nothing: the child's family holds
  nothing until the publication's ORs, and what those add is the parent's own.
  Taking the parent's `as->lock` here would make the publication wait, with the
  global lock held, on a clone of the parent, which holds that lock across its
  whole copy (audit round 37 P2-1).
- **A rival fork.** A peer thread's fork may give the parent a family between this
  fork's clone and its publication. If it does, the publication moves the child's
  space onto the parent's family, and the spare record is freed after the hold.

A space gets a family only at its own birth, as a fork's child, or at its first
sharing fork, as the parent. So two families never meet and never need merging.
Exec's fresh space starts in none.

**Writing the record.** Both writers run under `g_proc_table_lock`:

- **The publication.** It ORs into the family the parent's whole join, the parent's
  own word and the child's word.
- **The stamp.** `proc_image_stamp_locked` ORs a seal or the taint into every Proc on
  the stamped Proc's space, and now into that space's family as well.

**Reading the record.** The join reads `shared_maps`, the family record and the
space's own record of departed holders without taking any address space's lock. A
space with a family and at least one shared anonymous mapping ORs the family record
into the join's caps and flags and is `shared`. The count is read first, with
acquire. The unmap fold writes the family's taint into the space's record and only
then lowers the count, with a release store. So a join that sees the count lowered
also sees the fold. The fold itself must see every stamp that covers bytes the
space read before it unmapped them. A debugger writes a target only while holding
it stopped, a stop needs the debug owner, and the attach stamps the target's family
before it takes the slot, so the stamp happens before any write it covers. A full
fence ahead of the fold orders the CPU's earlier user loads, a load of such a write
among them, before the fold's family and taint reads (audit round 38 F4). The
range's uninstall, a broadcast TLBI and DSB, gives the same order, but it sits in
the caller. No VMA operation takes the count through zero while the bytes
stay mapped:

- a split inserts its pieces while the original still counts;
- a merge removes a piece while the survivor still counts;
- a `MAP_FIXED` replace that unmaps the last shared piece and maps a fresh region in
  its place is an unmap followed by a map, and the join may observe the state
  between them.

An earlier draft took `as->lock` for this read (round 36's close). That made every
join, taint read and elevation check under the global lock wait on any holder of a
family space's lock, including a clone, which held it across its whole copy then (audit
round 37 P2-1; in pieces since 2026-12-26, ARCH 6.5). The lock-free read also removes the `g_cap_grants.lock -> as->lock`
edge that the clearance redeem's join took.

**What the family costs in precision.** The family is coarser than the bytes, in two
ways. The operator accepted both, and both refuse more than strictly needed, never
less:

- A seal, taint or cap of any family member binds every member image that maps
  shared anonymous memory, even one that never mapped the region that member shares.
- In a member space, every shared anonymous mapping counts as shared, including one
  made after the fork that no other space maps.

**Why one snapshot at the fork is enough.** Caps grow only by elevation, and
elevation is refused for every Proc whose space belongs to a family and maps shared
anonymous memory. So once the publication has run, no sharer's caps grow. Before it,
the publication reads the parent's join under the lock that the elevation paths
hold. An elevation that raced ahead of the publication is therefore in the snapshot,
and one that comes after is refused. A Proc that joins a member space later, such as
an `RFMEM` peer or a later fork's child, carries caps bounded by a Proc already
weighed (I-2). A seal or taint taken after the fork arrives through the stamp.

A member space that has unmapped all its shared anonymous memory may elevate, and
that is sound. Its image no longer holds bytes that another member can reach: only a
fork maps a shared Burrow into a space, and the clone goes from parent to child. If
the space later maps new shared memory and forks again, that publication ORs its
raised caps into the family.

One fork needs care: a fork that is still in flight when the elevation lands (audit
round 37 P1-1). Its clone copied the parent's image while the parent still mapped
the shared memory, so the child maps it. If a peer thread then unmaps it and
elevates, a carve that read the parent's caps only at that moment would hand the
raised caps to a child whose image another member may already have debugged. The
carve therefore bounds the child twice: by the parent's caps read before the clone,
and by its caps now (`proc_fork_carve`). The result is the caps the parent held both
when the image was taken and at the carve. Without the race, the two reads are
equal. With it, the fork is linearized at its clone, which is the moment that fixed
the child's image.

**`shared` means "in a family, while mapping shared memory".** The record cannot tell
when another member unmapped its share or died, so the refusal is conservative. A Proc
that needs to elevate unmaps its shared memory first, which is what Linux's setuid
exec does implicitly. The record itself is never lifted, because bytes that a
departed sharer wrote, or kept secrets in, are still there.

**The taint follows the image across spaces, and outlives the mapping.** A debug
stamp through one member goes on the family record, not on the word of any Proc in
the other spaces: nothing can find those Procs cheaply. So every reader of the taint
asks the IMAGE through `proc_image_tainted_locked`. It checks the Proc's word, its
space's departed-holder record and, while the space maps shared anonymous memory, the
family's record. Those readers are the elevation refusal, the interaction bind's
sealed-and-untainted gate (`pts_interaction_locked`) and the fork's taint
inheritance. Because the taint is monotone in every direction (3.3), three points
also write it down where the record would otherwise lose it:

- An unmap of shared anonymous memory (`vma_remove_in`) ORs the family's taint into
  the space's `guards_ever` before it lowers `shared_maps` with a release store. A
  reader, which loads the count with acquire first, therefore sees either the
  mapping or the fold, never neither.
- The exec swap puts the image's taint on the Proc's word before the space goes.
- A fork inherits the parent's image taint, not only its word.

A taint stamped through the family after this space unmapped all its shared memory
does not reach it: that debug control happened after this image stopped holding the
bytes.

**A self-attach taints the image (operator vote 123; audit round 36 F4).** A fork
child whose caps were stripped can attach to its own `ctl`, through the reflexive
arm of the owner axis. The attach stamps the child's image, and with it the family
record. The sharing parent can then never elevate while it maps the shared memory.
Because the unmap fold and the exec carry write the taint down, it cannot elevate
after those either. The operator kept this behaviour. The attach claims the debug
slot, and the `ctl` descriptor that holds the claim can be handed to anyone, so the
claim marks every image the slot reaches. It only ever restricts, and a parent that
shares writable memory with a child already trusts that child with those bytes. The
same already happens within one space: a vfork child's attach taints its parent.

**Cost.** Constant per join and per taint read: a few atomic loads, with no lock and
no wait. The stamp and the publication touch the family record and the parent's
family pointer, and take no address space's lock. The clone may allocate one small
record. An ordinary space has no family and pays a NULL test.

**Witnesses.** These tests cover the join across spaces, and each has a control one
variable away (the same fork over a private map):

- `devproc.share_join_cover`, `devproc.share_join_elevation`,
  `devproc.share_join_seals`, `devproc.share_join_taint` and
  `devproc.share_join_fork_and_exec`;
- `pts.bind_weighs_shared_taint`.

Five more cover the family itself:

- `devproc.share_family_rival_fork` covers the rival fork's re-link. It also checks
  that the re-linked child's caps land in the family the parent reads.
- `devproc.share_family_counts_every_piece` covers the count across an `mprotect`
  split.
- `devproc.share_family_lifetime` covers the record's reference count.
- `devproc.share_family_second_fork_adopts` covers a clone of a space that already
  has a family. The clone takes the family's reference, and the publication hands
  nothing back.
- `devproc.share_family_fork_in_flight` covers the carve's two bounds against an
  unmap and an elevation landing between the clone and the carve.

The fork's inheritance and the exec swap run on a kernel-thread child's own thread.
Only a fork from EL0 clones a space, so three things in `rfork_internal` are checked
by review alone: the publication's call site, the spare put after the hold, and the
read of the parent's caps before the clone. The witnesses run the publication, and
call the carve, as it does.

**What this does NOT close.**

- **Weft `SHARED_IN` regions** (`burrow_share_into`) are writable in two spaces
  too, netd's and its client's, and they stay out of the join (operator vote 125,
  settled). Such a region is a protocol buffer that the server validates (I-37). It
  carries only that client's traffic and confers no authority of netd's. Joining
  netd's caps into the client's image would put every weft client out of its owner's
  debugger's reach and gain nothing. The residue is that a `NODUMP` netd's ring bytes
  can be read through the client's `mem`, and those bytes are the client's own
  traffic.
- A COW child's *private* copies are untouched: whether a copy of a secret is
  itself secret is still decision A.

### 3.5 The account rule (operator-voted 2026-12-25)

> **The owner axis admits only a target that is charged to the caller's memory
> account or to an account below it.** A same-principal caller anywhere else in the
> tree needs `CAP_DEBUG`/`CAP_HOSTOWNER`, as one that does not cover the target does.

**The defect.** A limit on a memory account binds the programs born under it
(SHARED-MEMORY-ACCOUNTING section 16). Such a program has its maker's principal and
may have all of its capabilities, so cover admitted it to any peer of equal
authority outside the account. It could attach, write that peer's registers and
memory, and have it allocate there. A limit was then no boundary against the other
programs of the same user. This is the general shape 3.1 names, authority that is
not a capability: which account a Proc is charged to is one more thing that cover
cannot see.

**Why the tree and not the limits.** The rule asks where the two accounts stand and
never whether a limit is set. Limits change while a debugger is attached, and a
debugger would learn from a refusal that somebody had set one. Where an account
stands never changes: a Proc's account is set at its birth, and an account's parent
when it is made. So the answer for one pair of Procs is the same for as long as both
live, and nothing has to be asked again when a limit moves.

**Why only the owner axis.** `CAP_DEBUG` and `CAP_HOSTOWNER` are authority over
Procs of any owner, given through the trusted path. A session and the boot services
are charged to accounts beside each other, so the rule on those axes would leave
nobody able to debug a service from a session. A program that is to be confined must
not be given either, which I-2 sees to at every fork.

**The image needs no join here.** Every other guard on an image is asked over all
who map it (3.3, 3.4). All who map one have one account: a fork gives the child its
parent's, with the space shared or copied, and only a spawn names another, for a
child that starts with an empty space. `rfork_internal` ends the kernel on a birth
that names an account and shares or copies memory, so a new caller cannot make the
sentence false in silence. Memory passed by offer and claim, and a Weft ring, is
shared across accounts and is outside the join for 3.4's reason.

**What it costs.** Each login has an account of its own, so a user logged in twice
cannot debug a program of one login from the other without `CAP_DEBUG`. A shell
still debugs everything it starts, under its own account or under a child account
that it made. The diagnostics behind the same predicate go the same way: `kstack`,
`wait`, and the addresses of code rows in `maps`.

**What it does not close.** Run control rests on the attach slot alone (4.3), so a
control file that is already attached and is then handed to a confined program still
stops and resumes its target. It writes neither registers nor memory for that
program: each of those asks the gate of whoever calls.

**Prior art.** Linux's Landlock lets a sandboxed process trace another only when the
tracee is in the tracer's own domain or one nested in it, which is this rule for
another kind of confinement. Linux cgroups have no such rule, and a process there
may drive a peer outside its memory cgroup.

**Tests.** `devproc.debug_stays_under_the_account` asks every pair of a tree of six
accounts, on the owner axis with equal and with greater capabilities and on both
capability axes, and then beside and below an account that has a limit.
`devproc.debug_account_attach` has a Proc born under an account write `attach` to one
charged there and to one outside. `/capacity-probe` does the same from EL0 with four
real programs. The check in `rfork_internal` is by review alone, since it ends the
kernel.

## 4. 8a-1 — the software-checkpoint tier

The first landing: a working cross-Proc inspector — stop a target at a checkpoint,
read/write its registers and memory, walk its unified user->kernel stack — with
NO debug-register code. This is the Plan 9 devproc model (stop at a syscall/note
boundary, not preemptively) realized on the Thylacine kernel.

### 4.1 The debug files (added to `devproc`, not a new Dev)

Ground truth: `devproc` (`dc='p'`) encodes qids as `(pid<<32)|subkind` with the
subkind occupying the full low 32 bits (0..5 used today — ample room). Per-pid
files today: `status`, `cmdline`, `ctl`, `ns`. The debug surface adds flat files
(no subdir — the 2-level walk stays intact):

| File | Mode | Semantics |
|---|---|---|
| `ctl` (extend) | `0600` | debug verbs (§4.3), per-verb I-39 gate, ADDED to the existing kill/killgrp parser |
| `mem` | `0600` | RW the target's user memory via its `pgtable_root`; **stopped-only** for both R and W (I-39); a non-resident VA (unfaulted lazy-anon / REVENANT FILE) reads as "not resident", and so does a device window (an MMIO, PCI BAR or host-memory leaf: its address is not RAM, the kernel has no pointer to copy through, and a byte copy is not a device access; Linux's remote access refuses a `VM_IO` mapping too, unless its driver supplies an `access` method) |
| `regs` | `0600` | RW the saved EL0 GPR frame (`x0..x30`, `SP_EL0`, `ELR_EL1`, `SPSR_EL1`); writes stopped-only |
| `fpregs` | `0600` | RW the saved FP/SIMD frame; stopped-only writes |
| `wait` | `0400` | read blocks until the target stops at a trap/checkpoint (the debugger's stop-notification channel) |
| `kregs` | `0400` | RO the kernel-side saved frame (`t->ctx` callee-saved + the kstack PC) + `tpidr_el0` — feeds the unified stack (§4.6). The kernel half goes only to the `CAP_DEBUG`/`CAP_HOSTOWNER` tier (I-16; the raw-address gate, §5b); the owner axis reads it as zero and gets `tpidr_el0` alone |

Every readable debug file gates at the READ site on the I-39 two-axis check
(modes are advisory — `devproc.perm_enforced==false`), following the
`devctl_kernel_base_readable` template. `ctl` open stays the bare
`dev_simple_open` shared with kill users; authority is per-verb at the write site
(§4.3). Adding these is: new `PQS_*` enum values, new `g_proc_pid_files[]` rows,
and new read/write dispatch cases — no walk-state-machine surgery.

### 4.2 The stop checkpoint (where a stopped thread parks)

The single structurally-safe park is the **EL0-return tail** (`vectors.S:328`
sync + the `0x480` IRQ tail): zero locks held, `preempt_count==0` guaranteed, the
clean saved EL0 frame at `kstack_base + KSTACK_TOTAL - 288`, and the DAIF-masked
`eret` still ahead. A stop becomes a **new fourth leg** there, ordered AFTER
`el0_return_die_check` (so death always wins over a stop) and BEFORE
`notes_deliver_at_el0_return` (so a stop wins over a note, and a note that
arrives during the stop is taken the moment the stop clears; §5g):

```
tail: preempt_check_irq -> el0_return_die_check -> STOP-CHECK -> [notes] -> eret
```

Both vectors run every leg: since #964 (2026-10-12) the `0x480` IRQ tail
branches into the synchronous one (`.Lel0_return`), so it delivers notes too
(`seam-el0-irq-tail-no-notes`, closed). Plan 9 orders the checkpoint the same
way (`notify` runs `procctl` before it looks at a note), and so does Linux, whose
ptrace signal-delivery-stop comes before the handler frame. Until 2026-10-05 the
notes leg ran first, so a note could end a thread with a stop pending, and a note
latched during a stop waited for the next synchronous entry (OPEN-BUGS
2026-09-30; the operator chose stop-first on 2026-10-05).

During a stop pending at the stop check the debugger sees the interrupted
context, not a handler frame. A note's frame is built after the stop clears, from
the registers as the debugger left them, as Linux builds the handler frame after
the signal-delivery-stop. A stop posted while the notes leg runs is taken like
any other, at the thread's next checkpoint: the thread erets into the frame the
leg built and parks in the IRQ tail of the stop's resched kick, after at most the
handler's first instruction, so that stop shows the handler's context.

**A stop the notes leg applies.** The notes leg can stop the thread itself: an
uncaught `tty:susp` or `tty:ttin` takes its default action there (`proc_job_stop_self`), before
any handler and whatever was queued first: Linux's `get_signal` stops before the
program runs an instruction of a handler it has picked. Behind a handler the stop
would wait for its end, and then for good where the mask that the handler returns
to holds the class. Beside a deliverable fatal note the stop is left, unless a
handler comes first whose mask holds that note and lets the stop in (PTY-DESIGN,
`specs/pty_stop_left.tla`). The thread must park before it runs another EL0 instruction, so after an applied
default stop the leg runs the die check and the stop check again, parks, and then
looks at the queue again. A delivery whose row goes back to the default
(`SA_RESETHAND`) can let out a second stop, and parks for it the same way, with the
handler's frame built and none of its instructions run. Linux does the same: `get_signal` parks in
`do_signal_stop` and then loops back for the next signal. Each pass starts
afresh, so it reads the handler address and the saved `sp` as the stop left them
(a peer's `SYS_NOTIFY`, a debugger's `regs` write). The re-passes count against
the notes leg's discard budget (`NOTE_QUEUE_DEPTH` passes in all per look, and a
tail looks twice at most, after a wait with a mask of its own), so the
masked tail stays bounded and a peer that floods the queue cannot hold the CPU in
it.

**The mask guard follows the order.** KERNEL_EXIT erets under an inherited mask
(#713, ARCH §8.12), so the last C call of each tail asserts that interrupts are
masked: the notes leg, on the EL0-return tail both vectors take and on the birth
tail of a held spawn (§5f). Until #964 the IRQ tail ended at the stop check. The birth tail runs the same order,
with its birth park in the stop leg's place.

On observing a pending stop, the thread transitions to `THREAD_SLEEPING` under
its `wait_lock` (the `sleep()` discipline) and sleeps on a per-Proc *debugger
rendez* — it does NOT proceed to `.Lexception_return`. Nothing parks at the tail
today (all legs are check-and-die / check-and-deliver), so a stop is the first
blocking tail path; it must park cleanly (sleep on a rendez, re-run the tail on
resume), never spin. It leaves the park only when its stop clears or its group
dies: an interrupt waits (§5g).

**The sharp line: a stop is NEVER observed inside `sleep()`/`tsleep()`.** That
slot is the #811 death-interruptible check, whose job is to *unwind* the syscall
(`SLEEP_INTR`). Death unwinds; a stop parks-and-reparks and MUST preserve the
in-progress syscall state. So a thread blocked deep in a syscall sleep is stopped
at the *next* checkpoint it reaches (Plan 9's `startsyscall` semantics), not by
interrupting the sleep. (An explicit-stop-of-a-sleeping-thread — a debugger that
wants a blocked thread to stop *now* — was deferred as a v1.x refinement here;
8c-1 ground-truthed it as the blocker for every multi-threaded Go target, so it
is now **designed as 8c-2 in §5c** — a nested park inside `sleep()` that best
satisfies this section's "preserve the in-progress syscall" principle.)

### 4.3 Run-control verbs (on `ctl`, the Plan 9 idiom)

The `ctl` write parser (today: `kill`/`killgrp`) gains debug verbs, each
authorized by the I-39 two-axis gate (distinct from the kill verbs' I-26 gate —
per-verb branching before dispatch):

- `attach` — claim the one-debugger slot (`Einuse` if taken); the claim is owned
  by this open ctl fd (§7.2).
- `stop` — request the target's threads park at their next checkpoint; blocks the
  writer until stopped (the Plan 9 `procstopwait` shape) or the target exits.
- `start` — resume (requires stopped); clears the stop flag, wakes the debugger
  rendez. Each woken thread re-runs `el0_return_die_check` after unpark, so a
  concurrently-flagged death still wins.
- `step` — resume for exactly one instruction (8a-2 wires this to the SS machine;
  8a-1 may approximate with syscall-granularity `startsyscall`).
- `waitstop` — block the writer until the target is stopped/exits (the
  notification join; mirrors `/proc/<pid>/wait`).
- `hwbreak <addr>` / `hwwatch <rwx> <addr> <len>` — 8a-2 only (arm the arm64
  registers, §5).
- `detach` — release the slot (implicit on ctl-fd close): resume + clear all
  breakpoints/watchpoints installed for this target.

### 4.4 Stop delivery (SMP)

Set a per-Proc stop flag (a new field, read at the EL0-return tail), then force
each of the target's threads to a checkpoint:

- A thread sleeping in a syscall or IRQ-preempted is already in the kernel; it
  reaches the tail when its syscall/handler returns.
- A thread RUNNING at EL0 on another CPU has no saved frame — send it a
  **targeted `gic_send_ipi(cpu, STOP_SGI)`** (SGIs 1/2/3 are reserved-and-free;
  the receive handler bumps a counter, the wake traps the CPU into `0x480` ->
  `preempt_check_irq` -> the tail). The 1 kHz tick is the floor if an IPI is
  missed.

The delivery mirrors the `proc_group_terminate` cascade (walk `p->threads`,
per-peer `wait_lock`) but wakes-and-reparks at the tail rather than terminating.
"Stopped" is reached when every non-EXITING thread of the target is parked on the
debugger rendez with `on_cpu==false`.

### 4.5 Cross-Proc memory + register access (new code)

Every `uaccess_*` and every `pgtable_root` reader today operates on the CURRENT
`TTBR0` only. The debug read/write is genuinely new:

- **Registers.** Once the target is stopped and `on_cpu==false` (the #788
  spin-until-off-cpu discipline — never trust `on_cpu==true`), its saved EL0
  frame is the topmost frame on its kstack at `kstack_base + KSTACK_TOTAL - 288`
  (`regs[31]` + `SP_EL0@0xF8` + `ELR_EL1@0x100` + `SPSR_EL1@0x108`). TLS/TTBR0
  are NOT in the trapframe — they are in `t->ctx` (`tpidr_el0@104`, `ttbr0@112`);
  the debugger reads TLS from `t->ctx.tpidr_el0` (load-bearing for Delve's Go `g`
  recovery, §11). Register writes are stopped-only (I-39) and land in the saved
  frame, taking effect on resume.
- **Memory.** A non-growing VA->PA walk cloned from `mmu_install_user_pte`
  (descend L0..L3 via `pa_to_kva` per level, bail on any `!PTE_VALID`, read the
  leaf, `pa_to_kva(leaf_pa)` for direct-map access) against the *target's*
  `pgtable_root`, taken under the target space's lock (`as->lock`, only tried
  inside the table-lock hold, 3.2) for a coherent VMA/PTE snapshot. An empty L3 (an unfaulted `BURROW_TYPE_ANON_LAZY` or REVENANT
  `BURROW_TYPE_FILE` page) reads as "not resident" — the debug reader does NOT
  drive `userland_demand_page` on the target (that path assumes `current` is the
  faulting Proc and would fault-in on the debugger's behalf; v1.0 reports
  not-resident, honest to the fault model). Cross-Proc writes obey I-13 (they
  reach only the target's own address space) and stopped-only. The rolling ASID
  (`context_id`) is never assumed stable — the walk keys on `pgtable_root`, not
  an ASID.

### 4.6 The unified user->kernel stack (the headline, 8a-1 half)

The Halls fp-chain walker becomes reusable on a live stopped thread (§2): expose
`halls_backtrace`/`halls_emit_code_addr`/`halls_peek`, pass explicit `[lo,hi)`
kstack bounds (`kstack_base .. kstack_base+kstack_size`) instead of the
`fp+512KiB` heuristic, and bypass `halls_frame_is_live` (which rejects
other-stack frames by design). Given the stopped thread's saved `x29` (from its
trapframe or `t->ctx`), the walker produces the kernel frames symbolized via the
HX-2 symtab (`func+offset`, already reloc-free + KASLR-independent). The user
frames come from the Go/native x29 chain walked over the target's mem (`mem`
file). Stitched at the SVC boundary (the syscall trampoline frame), this is the
single user->kernel call stack — every frame symbolized on-target (kernel via
HX-2, userspace via the ramfs `.symtab`); DWARF locals are the 8b host-`.elf`
plumbing (out of 8a scope, but the walk is here).

**As-built (8a-1b-gamma-3):** the walker is the ADDITIVE `halls_walk_kernel_frames`
(not a refactor of `halls_backtrace` — the dying-machine dump path stays
byte-for-byte unchanged), taking explicit `[lo,hi)` bounds + `fp+16<=hi`, fed by
`th->ctx.lr`/`th->ctx.fp`. **Stage 8b (§5b)** makes this walk available on a
*settled but not debug-stopped* thread (the blocked-in-syscall case the §4
headline needs) and defers source-line kernel DWARF to 8c.

---

## 5. 8a-2 — the arm64 hardware-debug tier

Gated behind the audited 8a-1 checkpoint tier and the empirical HVF verify. Adds
the debug registers so breakpoints/watchpoints/single-step work — never a
software `BRK` (I-12 W^X: text is RO+X; I-36: a `BRK` written into one debuggee's
text corrupts the page shared by every process running that binary via the
REVENANT Image cache). This decision is not merely principled — it is FORCED: the
same two invariants make Delve's default software-breakpoint path impossible, so
the `proc_thylacine` backend (8c) routes breakpoints to this HW path.

### 5.1 Boot: unlock + enumerate

- Clear the OS Lock at boot (it is LOCKED at reset): `OSLAR_EL1=0` +
  `OSDLR_EL1=0` + `ISB`. QEMU models this (TCG + HVF).
- Enumerate `hwfeat.c`: read `ID_AA64DFR0_EL1` (`.BRPs`/`.WRPs` = count-1;
  architectural min 2/2, QEMU cortex-a57 = 6/4) into `g_hw_features`. (Today
  `hwfeat.c` reads ISAR0/1 + PFR0/1, not DFR0.)

### 5.2 EL0 breakpoint / watchpoint recipe

- **Breakpoint** `DBGBCR<n>_EL1 = 0x1E5` (`E=1`, `PMC=0b10` EL0-only, `BAS=0xF`,
  `HMC=0`, `SSC=0b00`, unlinked); `DBGBVR<n>_EL1` = 4-byte-aligned user VA with
  correct RESS sign-extension. `ISB` after every `DBGB*` write.
- **Watchpoint** `DBGWCR<n>_EL1` (`E=1`, `PAC=0b10` EL0, `LSC`=load/store,
  8-bit `BAS`, `MASK` for >8-byte power-of-2 ranges); `DBGWVR<n>_EL1` =
  8-byte-aligned VA. FAR on a watchpoint exception may be imprecise -> a
  closest-match heuristic (the Linux `get_distance_from_watchpoint` shape).
- `MDSCR_EL1.MDE=1` to enable HW bp/wp exceptions. No `KDE`, no `PSTATE.D` change
  (EL0 debug from EL1, §2).

### 5.3 Per-thread register install (load-bearing)

The DBGB*/DBGW* registers are the single physical unit set — NOT auto-banked, and
`PMC=EL0` alone does NOT isolate two processes sharing a user VA. So the debugged
thread's breakpoints are installed (write `DBGBVR/DBGBCR` + set `MDE`) on
context-switch-IN and disabled on switch-OUT, keyed to the target thread (the
Linux per-task model). This is a scheduler-adjacent hook (`sched.c` switch path)
— it composes with the on_cpu protocol and must be prosecuted for the SMP race
(a breakpoint installed for thread A must never fire for thread B on another CPU).

### 5.4 EC routing (the exception side)

Route the four debug ECs from EL0 in `exception_sync_lower_el_impl`'s
`switch(ec)` (the clean insertion point at `exception.c:349`), replacing today's
`default -> proc_fault_terminate(SNARE_ILL)` (and the `EC_BRK -> SNARE_BRK`
"Phase 5+ concern" arm):

- `0x30` breakpoint (ELR=PC; no bp-number in base arch -> identify by matching
  ELR against the target's DBGBVRs),
- `0x32` software step (ELR=next PC; `EX`=stepped-was-load/store-exclusive),
- `0x34` watchpoint (FAR=VA, possibly imprecise; `WnR`),

each delivering the stop to the debugger via the `/proc/<pid>/wait` channel and
parking the thread (§4.2) instead of terminating the Proc. The kernel-side
(`exception_sync_curr_el`) debug-EC arms stay `extinction` (kernel self-debug is
§9, deferred).

### 5.5 Single-step + the step-over-breakpoint dance

- **Step**: `MDSCR_EL1.SS=1` + `SPSR_EL1.SS=1` (bit 21) in the resumed EL0 frame
  -> Active-not-pending -> one instruction -> EC `0x32` to EL1 -> re-park at the
  tail. Re-set `SPSR.SS` to keep stepping; clear `MDSCR.SS` to stop. Returning
  with `SPSR.SS=0` while `MDSCR.SS=1` is Active-pending = stuck-PC re-trap — the
  classic bug to avoid.
- **A step that meets a note.** The tail runs its stop check before its notes
  (§4.2), so a step-resume can leave the park with a note pending. A note with a
  handler takes the step: the delivery clears `SPSR.SS` in the trapframe before
  it saves the interrupted context or builds the handler frame, the eret takes the
  EC `0x32` at once, and the step reports at the handler's first instruction,
  before it runs. That is Linux's rule (arm64 `handle_signal`: "Step into the
  signal handler if we are stepping"; `signal_delivered` then stops the tracee
  with `ptrace_notify(SIGTRAP)`). It traps exactly once, because completing the
  step clears `MDSCR.SS`. Because the clear comes first, the saved context never
  carries `SS` either: the bit is the kernel's step machine, not the program's
  state. So the return through `SYS_NOTED` or `rt_sigreturn` comes back with
  `SPSR.SS=0`, and an outstanding step completes at the restored PC, as the step
  of any other syscall completes at the instruction after it. Linux re-derives the
  bit on every sigreturn for the same reason (`valid_user_regs` ->
  `user_regs_reset_single_step`). A note whose action ends the thread ends the
  step with it: the step write fails with `T_E_SRCH` (the target no longer lives),
  never success. A note whose default action stops the thread (an uncaught `tty:susp`) parks it
  before the step runs (§4.2), and the step stays outstanding until the job stop
  ends, as a step of a job-stopped target does: neither stop owner can run the
  other's stop (`specs/pty_stop.tla` `StopCompatI39`).
- **Step-over-breakpoint** (mandatory): a thread resuming at a breakpointed PC
  re-traps forever. On resume, if the PC matches an armed breakpoint, disable
  that bp's `E` bit, single-step one instruction, re-enable it (the Linux
  `try_step_suspended_breakpoints` + `suspended_step` machinery). Watchpoints are
  disabled across the step (the kernel can trigger them via an unprivileged
  access).
- **A step belongs to its slot.** A whole-Proc stop supersedes a pending step
  (8a-2c F1), and so do a `detach` and the ctl-fd close's release: each clears
  every thread's armed step and step-over (`proc_debug_cancel_steps_locked`), so
  the next attacher never meets a stop it did not ask for. The step's wait for
  the re-stop ends when the slot is released (a `detach` from another thread of
  the debugger; the writer holds its own ctl fd for the whole write, so a close
  cannot land mid-step), when the target is gone, and when its group is dying
  (§5g). Only the re-stop completes the step: a wait that ends any other way
  fails the write with `T_E_SRCH`, never success -- the target no longer lives,
  or the caller no longer holds it, as ptrace(2) answers `ESRCH` for a tracee
  that does not exist or is not traced by the caller.
- Note the Cortex-A76 erratum 1463225 (step-into-SVC) for real hardware
  (Lazarus); QEMU/HVF is unaffected.

---

## 5b. Stage 8b — the cross-boundary unified stack (settled-thread inspect)

Stage 8b makes §4.6's headline first-class and closes the one gap ground truth
surfaced. It delivers two things and defers a third (all three user-voted
2026-07-16):

1. **The stitch** — one `user -> kernel` call stack. The kernel already exposes
   both halves: the user frames via `regs` + `mem` (a stopped target), the kernel
   frames via `kstack` (the additive `halls_walk_kernel_frames` fp-chain,
   symbolized `func+offset` via the HX-2 symtab). The debugger concatenates them
   at the SVC boundary. This is consumer-side (dlv's `proc_thylacine` backend at
   8c does the full user fp-walk + DWARF); 8b proves the kernel *provides* both
   halves and they classify + stitch (user = TTBR0 VAs; kernel = named TTBR1).

2. **The settled-thread kernel-stack inspect** — the new kernel work, and the
   answer to the gap. The 8a debug-stop parks a target **only at the EL0-return
   tail** (a syscall *complete*, §4.2), so a debug-stopped thread's `kstack` shows
   the return-tail path, **not** the deep `blocked-in-channel-recv -> sched.c::sleep
   -> the exact rendez` stack the §4 headline promises. Worse, a thread genuinely
   *hung* in a syscall never reaches the tail, so a debug-stop never takes — you
   cannot freeze a hung thread to look at it. The fix is the **Linux
   `/proc/<pid>/stack` + Plan 9 model**: reading a *settled* (`on_cpu==false`)
   thread's kernel stack is a **read-only inspection**, distinct from and strictly
   weaker than a debug-stop — no execution control, no user-memory access. So
   `/proc/<pid>/kstack` reads the focus thread's (else main's; 5c.7) kernel
   fp-chain whenever it is
   settled (parked on **any** rendez — the pipe rendez, the torpor rendez, the
   debug rendez), **without requiring `debug_stop_req`**. "Why is this thread
   hung" becomes a `cat /proc/<pid>/kstack` — the single most useful debug
   diagnostic, available even without attaching.

3. **Kernel DWARF — DEFERRED to 8c.** 8b ships `func+offset` kernel symbolization
   (HX-2, already on-target: reloc-free, KASLR-independent). Source-line mapping +
   kernel-frame locals need the kernel ELF's DWARF (a few MB) *and* an on-device
   DWARF reader — neither exists yet, and dlv (8c) brings Go's `debug/dwarf`
   reader (the consumer) with it. Shipping MB of `.debug_*` + a bespoke reader with
   no consumer in 8b is premature; it lands at 8c where the reader + the consumer
   arrive together. (Chunk-completeness deferral, user-signed-off 2026-07-16.)

### 5b.1 The safety of reading a settled-but-not-stopped thread

Relaxing the `kstack` gate from `fully_stopped` to `settled` (`on_cpu==false`)
must not weaken memory-safety. It does not:

- **Lifetime** — the read holds `g_proc_table_lock` (via `proc_for_each`), which
  pins the target *reachable*; `wait_pid` UNLINKS the ZOMBIE from the table under
  `g_proc_table_lock` (`proc_unlink_child`) BEFORE the lock-free `thread_free`, so
  no reachable target's Thread can be freed under the read — ALIVE or
  ZOMBIE-unreaped alike (every thread of a reachable ZOMBIE is `THREAD_EXITING`,
  marked under the lock, so `devproc_focus_thread` returns NULL and the read is
  empty). The load-bearing pin is the unlink-before-free ordering, not "ALIVE"
  per se. (v1.0 reads one thread, the focus else main; per-tid — which would walk
  any thread — is v1.x and MUST preserve this ordering. Holotype F2.)
- **Bounded walk** — `halls_walk_kernel_frames` gates every deref to the thread's
  own usable kstack `[base+guard, base+size)` + `fp+16 <= hi`. A thread that
  *wakes and runs* mid-walk (a wake takes the rendez/rq locks, NOT
  `g_proc_table_lock`, so it is not excluded) can mutate its own kstack and
  `th->ctx` under the read — a **torn `u64`** fp/lr or a garbage frame link — but
  every deref stays inside the thread's own kstack and an out-of-range link stops
  the walk. So the walk is memory-safe **regardless** of the target's concurrent
  execution.
- **Consistency = best-effort** (the Linux `/proc/stack` contract). A genuinely
  *sleeping* thread (blocked on a rendez) has a stable kstack until it is woken,
  so the common case — inspect a hung/blocked thread — is coherent. A running or
  waking thread yields a possibly-inconsistent (but bounded, never unsafe) frame
  list. `on_cpu==true` is reported as `running` (no meaningful saved frame — the
  live registers are in hardware, not `th->ctx`), not walked.
- **No new race with the stop machinery** — the inspect reads `th->ctx` +
  kstack memory; it touches neither `debug_stop_req` nor the park/wake protocol
  nor the death path, so `specs/debug_stop.tla` is **unchanged** (the read is a
  gate condition, not a state-machine transition — like the 8a `mem`/`regs`
  reads). The gate change is prose-validated (this section + the focused audit),
  not a spec extension.

### 5b.2 The I-39 refinement

I-39's "register/memory access is only permitted on a stopped target" is refined
(not weakened) to name the diagnostic-inspect tier explicitly:

> A read-only inspection of a **settled** (`on_cpu==false`) thread's **kernel**
> stack (`/proc/<pid>/kstack`) is I-39-*authorized* (the same owner-or-`CAP_DEBUG`/
> `CAP_HOSTOWNER` gate) but does **not** require a debug-stop — the Linux
> `/proc/<pid>/stack` diagnostic tier. It is memory-safe (bounded to the thread's
> own kstack) and best-effort-consistent. **User memory, user registers, and all
> execution control (stop/step/write) remain stopped-only.** The inspect confers
> no authority beyond the gate and controls no execution — it is strictly weaker
> than a debug-stop.

**The raw-address gate (I-16; holotype F1).** A kstack line's raw slid `addr` +
unslid `link` reveal the KASLR slide (`koff = addr − link`), an I-16 secret
`/ctl/kernel-base` gates behind `CAP_HOSTOWNER` (#57a). So `devproc_format_kstack`
emits them ONLY to a `CAP_DEBUG`/`CAP_HOSTOWNER` caller (the debugger tier — it
reads `/ctl/kernel-base` anyway + needs raw addrs to correlate with the kernel
DWARF at 8c); the **owner axis** gets the KASLR-INDEPENDENT symbolic form
(`#N  name+0xsoff` — link-relative, no slide), which IS the "why is it hung"
diagnostic. Without this, an unprivileged owner reads its own `koff` off a settled
head thread — 8b widened the pre-existing 8a owner-`attach`-and-`stop`-another-
owned-Proc path (which reached the same raw kstack) to a no-attach self-read.

**`kregs` takes the same gate (2026-09-24).** Its kernel half is the same secret in
another form: a debug-parked thread's `ctx.lr` is the return into `sched`, so `lr`
minus that site's link address is the slide, and `fp`, `sp` and `x19`–`x28` are kernel
stack and heap addresses. It reached the owner axis unconditionally from 8a until the
seal's round-3 self-audit found it; the kstack fix above never covered it.
`devproc_build_regs` now fills the kernel half only for the `CAP_DEBUG`/`CAP_HOSTOWNER`
tier. The owner axis reads those fields as zero and keeps `tpidr_el0`, the one field a
debugger of its own program reads (Delve's `g` recovery). The in-guest `/debug-probe`
runs on the owner axis and asserts the zeroes.

### 5b.3 v1.x seams

- **Per-tid inspect** (`/proc/<pid>/thread/<tid>/kstack`) — 8b reads one
  thread (the focus, else main); the specific blocked M of a multi-thread Go proc is v1.x.
- **The user frames of a *hung* thread** — the full `user + kernel` unified stack
  of a thread blocked mid-syscall needs the user `regs`/`mem` of a non-stopped
  thread, a larger (and genuinely racier) relaxation the vote deliberately did not
  take. 8b delivers the *kernel* half for a blocked thread (the "where is it
  stuck" answer) and the full stitch for a *stopped* thread; joining them is v1.x.
- **Source-line kernel DWARF** — 8c (above).

---

## 5c. Stage 8c-2 — explicit stop-of-a-sleeper (the multi-thread-stop refinement)

**Status: AS-BUILT (2026-07-17). Signed off; kernel impl landed; the E2E is live
+ boot-fatal (DELVE-PORT-DESIGN §18).** Owed pre-close: the SMP gate + a focused
Fable holotype + the ARCH/CLAUDE I-39 as-built-row updates. This is the v1.x
refinement §4.2 named ("an explicit-stop-of-a-sleeping-thread … is a v1.x
refinement"), pulled forward because 8c-1 ground-truthed it as the blocker for
**every real Go target**.

### 5c.1 The seam (ground-truthed at 8c-1, DELVE-PORT-DESIGN §17)

§4.4 assumed "a thread sleeping in a syscall … reaches the tail when its
syscall/handler returns." That holds for a thread whose syscall is *about to
return* — but **not** for one blocked in an *indefinite* wait. A multi-threaded
Go target always parks idle M threads in an indefinite `futex`/torpor wait; they
sit on the torpor rendez, never on `debug_rendez`, and never return to the tail
on their own. So `devproc_all_threads_parked` (every non-EXITING thread on its
*own* `debug_rendez`, `on_cpu==false`) is never satisfied → the target never
becomes fully-stopped → the debugger's blocking `stop` (the `procstopwait` shape)
hangs forever. `debug-child` (one Rust yield loop) stops fine; Ambush attaching
to any Go program hangs. This is the Linux `ptrace` group-stop (a `SIGSTOP`
interrupts the futex wait *in-kernel*) that Thylacine deferred.

### 5c.2 The mechanism — a nested park **inside** `sleep()` (recommended)

§4.2's governing principle is *"a stop must **preserve** the in-progress syscall
state."* §4.2 framed the choice as tail-park (preserve) vs sleep-unwind (destroy)
and picked tail-park — but it did not consider a **third** option that best
satisfies its own principle for a sleeper: **park the sleeper in place, on
`debug_rendez`, and re-block on resume.** The syscall is never unwound; it stays
on the stack and resumes exactly where it blocked.

`sleep()`/`tsleep()` (the two primitives every #811-death-interruptible site
calls) gain a **stop-detour**, checked at the same wake point as the #811
death-check, in the death-wins order:

1. On wake, **die-check first** (existing #811): if `group_exit_msg` is set →
   `SLEEP_INTR` → unwind → `el0_return_die_check` → the thread dies. *Death always
   wins over a stop*, exactly as at the tail.
2. Else if the per-Proc **stop flag** is set → **re-park on `debug_rendez`** via a
   register-then-observe under `wait_lock` (the I-9 shape): set
   `rendez_blocked_on = &debug_rendez`, re-check the stop flag, and sleep on
   `debug_rendez` if it is still set (else fall through — the debugger already
   resumed). The debugger's confirm-walk takes the *same* `wait_lock`, so it
   confirms only a sleeper that has genuinely re-parked — no lost stop. The
   park sleeps death-only: group death ends it, a latched interrupt does not
   (§5g).
3. On resume (`start` clears the stop flag + wakes `debug_rendez`), the sleeper
   re-registers on its **original** rendez (the existing `sleep()`
   register-then-observe), re-checks its original condition, and re-blocks or
   returns. A condition that became true during the stop (e.g. data arrived via an
   IRQ while every peer was frozen) is seen by the re-check — **no lost data, no
   spurious `EINTR`, no restart machinery.**

The delivery side: **`proc_debug_stop_deliver` gains a wake of the target's
sleepers** — it walks `p->threads` and wakes each parked one (each under its
`wait_lock`), the *exact* cascade `proc_group_terminate` already runs for the
#811 death-wake, but arming the stop-detour instead of the die. A running peer is
still IPI'd to the tail (§4.4, unchanged). So the whole change reuses the shipped
#811 wait/wake substrate; the only genuinely new code is the stop arm of the
`sleep()` detour.

**Lock discipline (why parking in `sleep()` is safe):** `sleep()` atomically
releases the caller's condition lock before sleeping, and by the existing
sleeper-holds-no-locks discipline (a sleeper holding an unrelated lock would
already deadlock its peers) the thread holds *no* locks at the park point — so
the nested `debug_rendez` park strands nothing, unlike a die-in-place. This is
precisely why §4.2 could not park a *dying* thread in `sleep()` (death must
unwind to release the syscall's frame) but a *stopped* thread can (it resumes and
continues).

### 5c.3 The rejected alternative — unwind-to-tail + syscall restart (Linux ERESTARTSYS)

The other option: on a stop-wake, propagate `SLEEP_INTR` up the syscall like a
death, park at the *tail* (reusing the audited tail handshake), and on resume
**restart** the syscall from its `SVC` (rewind `ELR_EL1`). Rejected: it needs the
full ERESTARTSYS machinery — every blocking syscall handler must distinguish
"unwound for stop" from "unwound for death" and re-execute rather than return
`EINTR`, and every such syscall must be idempotent-from-`SVC`. That is a change
across *every* #811 site + handler, versus 5c.2's change to the *two* `sleep`
primitives, and it can surface a spurious `EINTR` if any handler mis-implements
restart. 5c.2 preserves the syscall literally; ERESTARTSYS destroys-and-recreates
it. (It is recorded here so the signoff weighs both; the recommendation is 5c.2.)

### 5c.4 Invariants + the spec

No new §28 invariant number — **I-9 generalized** (the sleeper's nested park is a
register-then-observe leg; no stop-wake is lost between a sleeper re-parking and
the debugger confirming) and I-39 unchanged (authority/stopped-only gates are
untouched; a stopped sleeper is as inspectable as a tail-parked thread). **Safety
is untouched** — a sleeping thread is `off-cpu` and never confirmable until it
re-parks, so `NoEL0AfterStopped` stays vacuously safe; the seam is purely a
**liveness** bug (the halt never completes).

`specs/debug_stop.tla` is extended model-first (spec-first RE-ENABLED for this
surface): a new `"sleep"` PC, `EnterSleep` (a thread blocks), and
`StopWakesSleeper` (the stop/death drives a sleeper to its park), plus the
liveness property **`EventuallyStopSettles`** (once a stop is owned, the target
eventually settles — all parked/dead, or the stop cleared) and the buggy knob
**`BUGGY_STOP_SKIPS_SLEEPER`** (the v1.0 skip → the executable counterexample).
The model routes the woken sleeper through the register-then-observe handshake to
its park; that handshake is the load-bearing part and is identical whether the
impl places it inside `sleep()` (5c.2) or at the tail (5c.3), so the spec's
wake-completeness + death-wins + I-9 + liveness properties bind either mechanism.
Verified: the clean cfg is TLC-green (Safety + `EventuallyAllDead` +
`EventuallyResumed` + `EventuallyStopSettles`; 2952 distinct states, depth 29) and
`debug_stop_buggy_stop_skips_sleeper.cfg` violates `EventuallyStopSettles`.

### 5c.5 Audit obligations + impl plan (held for signoff)

An SMP wait/wake change on the most bug-prone lineage (#788/#806/#860/#809/#811/#68)
→ a focused Fable holotype + the SMP gate. Prosecute: the sleeper's re-park I-9
(no stop-wake lost between the wake and the `debug_rendez` register-then-observe);
**death-wins** in the detour (the die-check precedes the stop-check on wake,
exactly as at the tail — a stop racing a group-terminate never re-parks a dying
sleeper); no lost/double wake across `start`/`detach`/close/death (the
`ExactlyOnceResume` latch extends to the nested park); the **cond-changed-during-
stop** re-check (the resume re-registers on the original rendez + re-checks — no
lost wakeup, no stale return); the lock discipline (a sleeper holds no locks at
the park point — audit every `sleep()`/`tsleep()` caller for a held lock across
the wait); and the interaction with 8a-2 single-step / the fault-stop
(`proc_debug_fault_stop`) delivery. Impl surface (est.): `kernel/sched.c`
(`sleep`/`tsleep` stop-detour), `kernel/proc.c` (`proc_debug_stop_deliver`
sleeper-wake walk), `kernel/devproc.c` (unchanged — `devproc_all_threads_parked`
already accepts a `debug_rendez` park wherever it happens). The `ambush-probe`
stage B flips from `ATTACH_ENABLED=false` to a gated assertion (goroutines / bt /
print against the now-stoppable Go target), the runtime witness.

### 5c.6 As-built — the #88 trapframe regression + the #89 reader-role seam

The 5c.2 detour landed (`kernel/sched.c` `sleep`/`tsleep` stop-detour +
`kernel/proc.c` `proc_debug_stop_sleeper_park` + the `proc_debug_stop_deliver`
sleeper-wake walk). Two follow-ups surfaced at the close.

**#88 (fixed in 8c-2).** §5c.5's "devproc.c unchanged" assumption was WRONG in one
respect: `devproc_all_threads_parked` does accept a `debug_rendez` park wherever it
happens, but `devproc_build_regs` (`/proc/<pid>/regs`) reads the HEAD thread's
`debug_trapframe`, which **only** `el0_return_stop_check` (the EL0-return TAIL park)
sets — from its vector `ctx`. A **detour-parked** thread never reaches that tail
while stopped, so its `debug_trapframe` stayed NULL, and `bt`/`print` on a multi-M
Go target whose head thread was sleeping-in-a-syscall at stop-time (Go's sysmon in
`nanosleep`→`tsleep`, or the elected 9P reader) intermittently EPERM'd (NULL frame
→ build_regs returns 0 → `-1`). The signature that ground-truthed it: `goroutines`
(a `/proc/mem` read, needs no trapframe) ALWAYS succeeds; `bt`+`print` (both
`/proc/regs`) fail. **Fix:** capture the EL0-entry frame at the single EL0-sync
choke point — `arch/arm64/exception.c::exception_sync_lower_el_impl` sets
`current_thread()->debug_trapframe = ctx` at entry, so a syscall/fault-blocked
detour-parked thread reports the correct "ptrace at the syscall boundary" EL0
register state (the outermost EL0→EL1 frame, valid on the kstack for the whole
syscall). Read-gated on fully-stopped (a parked thread always has a fresh frame —
tail-park overrides with its return ctx; detour-park is mid-syscall), so the
between-syscalls stale value is never observed and a non-debugged Proc never reads
its own. No new field. Verified 16/16 smp8 boots.

Corollary seam (pre-existing, unchanged by #88): a `step` on a detour-parked
(syscall-blocked) thread — the focus, else main — now reads a valid PC but arms
`SPSR.SS` in a frame the detour-resume does not `eret` from, so the single-step is
ineffective — the thread is in a syscall, not at an EL0 instruction. This was already broken (NULL trapframe)
before #88; the per-thread `/proc/<pid>/thread/<tid>/` step is its v1.x home.

**#89 (fixed in 8c-3, as-built).** The elected 9P-reader role (the #841
`reader_active`) was HELD across the detour-park: a debugged Proc whose thread
holds the **system** Stratum client's reader role at stop-time froze system-FS
(`/bin`, `/lib`) for every survivor Proc sharing that client, until the debugger
continued/detached. Per-user home clients (A-5b `--single-session`) are isolated,
so the surface was the system client only; the freeze was bounded to the
debug-stop duration (developer-controlled). The fix mirrors the death path's
role-release, composed of three mechanisms:

The fix is **FRAME-ATOMIC** (the 8c-3 holotype F1 correction — see below): the
elected reader is interruptible-by-a-stop ONLY at a frame boundary and blocks a
mid-frame stop through. It is composed of a fourth flag plus three role-release
mechanisms:

0. **`Thread.stop_no_park`** (a 2nd per-Thread bool in the same padding). The
   `reader_recv_frame` wrapper holds it for the WHOLE recv tenure. A stop hitting
   the recv MID-FRAME (bytes already consumed, `stop_unwinds` false) must NOT
   unwind (would discard the partial frame → desync) NOR park in place (holds
   `reader_active` + pins the partial frame): the `sleep()`/`tsleep()` detour, when
   `stop_no_park` is set and `stop_unwinds` is clear, FALLS THROUGH to the normal
   register+sched so the reader finishes the frame (bounded by the trusted server's
   chunked delivery), then unwinds at the next boundary. Both flags are cleared on
   the wrapper's exit so a following role-free park PARKS.
1. **`Thread.stop_unwinds`** (a per-Thread bool, in the `debug_ss_armed` padding
   — no struct-size change). `reader_recv_frame` sets it `= (got == 0)` PER-CHUNK,
   so a stop unwinds ONLY at a clean frame boundary (no bytes consumed). The
   `sleep()`/`tsleep()` detour, when it is set, RETURNS `SLEEP_INTR`/`TSLEEP_INTR`
   — reusing the death-interrupt propagation the transport recv already tolerates
   (it leaves the transport reusable, no `ERROR` latch) — INSTEAD of parking in
   place. So the recv unwinds to `client_wait`, which detects the stop
   (`debug_stop_req` set, not dying), releases +
   `client_handoff_reader_locked`s the role, parks role-free
   (`proc_debug_stop_sleeper_park`, with `stop_unwinds` cleared so it parks), and
   re-elects on resume (the re-loop's `rpc->done` may already be true — a survivor
   demuxed the reply while stopped). Every other sleep outside the 9P client
   (both flags clear — Go's sysmon `nanosleep`, a futex wait) parks in place
   (the 8c-2 default, preserving the syscall). Every other sleep INSIDE the
   client unwinds the same way since the 2026-09-30 amendment below.
2. **A top-of-loop stop guard** in `client_wait`: a debug-stopped thread reaching
   `client_wait` fresh (a mid-syscall stop) parks PROMPTLY (never elects); it
   re-hands-off first if it was handed `be_reader` (the handed-then-stopped race).
3. **The handoff skips an op whose thread is parked for a stop.** The released
   role must land on a SURVIVOR, not bounce to a stopped sibling — a stopped
   sibling's thread has parked, so its `rpc->rendez` has no waiter and the
   `be_reader` wakeup would be a no-op (a lost role). As built at 8c-3 the handoff
   read the owner's stop flags (`p9_rpc.owner`, the submitting Proc); since the
   2026-09-30 amendment it reads `rpc->stop_parked`, which the parked thread sets
   itself under `c->lock`. If no survivor op is pending, the handoff finds nothing
   → the role is dropped (`reader_active` is already false) → a future op
   self-elects, and so does the stopped op's own thread when it resumes.

4. **F2 — the role-release covers ALL FOUR `reader_active` sites.** Centralizing
   the flags in `reader_recv_frame` gives the block-through to every caller, and
   each handles its stop-return without killing the shared session or spinning:
   the `client_pump_or_park_locked` self-pump skipped `client_mark_dead_locked` on a
   `client_stop_pending` unwind (since 2026-12-25 it sleeps outside the transport, so no
   stop can unwind its read: ARCH 21.13 part 3); the wait for a tag and for room
   (`client_await_frame_locked`, ARCH 21.13; until 2026-12-25 `client_send_flow` and
   `client_drain_until_free_tag`) PARKS a stopped sender at its loop top, before
   anything is built — WITHOUT
   this a stop-unwound self-pump drains nothing, so `c2s` never frees, the wait
   spins, the Proc never fully-stops, and the debugger's stop HANGS. The
   fourth site is the waiters' pump, `p9_client_reader_pump_ready` (LOOM.md 8.6,
   as built 2026-10-06; it replaced `pump_once` and the kproc-only
   `pump_once_deadline`), which serves EL0 and kproc callers alike. It reads
   only what is waiting and never sleeps in a recv, so no stop or death unwinds
   it, and it leaves the stop latches alone: one left set would unwind the
   thread's next sleep, whatever that sleep waits for.

**Why frame-atomic (the 8c-3 holotype F1 [P1]).** The FIRST fix (set `stop_unwinds`
for the whole recv, a plain unwind) was WRONG: delivery is CHUNKED, so a stop can
unwind mid-frame and desync. `srvconn_client_recv` tsleeps when the ring is EMPTY
(`count == 0`), but under pipelining depth ≥ 2 + ring pressure a frame is SPLIT
across the ring in time (`srvconn` `chan_ring` short-read/write + a wrendez park
when the frame doesn't fit), so the reader consumes a partial frame and its next
recv (for the tail) tsleeps MID-FRAME (`got > 0`). A stop-unwind there discards the
consumed bytes → a survivor's fresh `reader_recv_frame` reads the frame TAIL as a
header → shared SYSTEM-Stratum session death / task-#50 silent misframe. The
frame-atomic design (mechanisms 0 + 1) closes it for the STOP path. The IDENTICAL
death-path mid-frame unwind — the `#811` die-check below the detour is UNCHANGED,
so a death still unwinds mid-frame — is a PRE-EXISTING #841/#811 latent (grep-
confirmed: the #841/#845 audits never analyzed it) that #89 does not introduce but
would WIDEN from Proc-death (rare, terminal) to a debug stop (normal, repeatable);
it is **owned + tracked as task #90** (fixing it narrows #811 universal
death-interruptible sleep for this one recv → a §28 refinement → user-deferred to
its own spec-first sub-chunk).

`DeathWinsOverStop` holds at every branch (the dying check precedes the stop check
in the recv loop, the top-of-loop, and the role-free park; a death still unwinds a
mid-frame block-through via the die-check below the detour). NO new §28 invariant
and NO spec change (the reader-role is below the `9p_client.tla` +
`debug_stop.tla` models, both re-verified GREEN; validated by the focused 8c-3
Fable holotype + the `9p_client.handoff_skips_debug_stopped_owner` regression (since the
2026-09-30 amendment `9p_client.handoff_skips_stop_parked`) +
the SMP gate; the block-through decision lives in the sched detour, kproc-immune,
so it has no deterministic kproc regression — the SMP gate + reasoning are its
durable coverage).

**The waiters-and-stops amendment (2026-09-30, as-built).** 8c-3 gave the
unwind to the reader only. A thread waiting in the client for someone else's
reading — the non-reader sleep in `client_wait`, a flush(5) wait, a #349
send-list park — still parked IN PLACE inside that sleep, where the client
cannot see it. Two defects followed:

- **A stopped waiter resumed with no reader.** If the reader departed during the
  stop, the handoff skipped the stopped op and, with nothing else pending,
  dropped the role. On resume the thread re-checked only its own sleep condition
  (`done`, `dead`, `be_reader`, `flushed`), all false, and slept on with its
  reply unread: it never re-ran the election, though it was itself the survivor
  mechanism 3 counted on.
- **A stop snapshot went stale.** The handoff and the owed-tag check
  (`client_tag_owed_locked`, flush(5)) read the owner's stop flags once. An owner
  whose stop cleared and who was stopped again before it ran stayed inside the
  nested park: the handoff designated it (a wake that landed on nothing), and a
  tag drainer that counted on its dispatch waited out the new stop.

Every client sleep now takes the reader's treatment. `stop_unwinds` is set
around it, so a stop unwinds the sleep (`SLEEP_INTR`, with `stop_unwound`
latched) instead of parking in place, and the client's own loop, which already
checks `client_stop_pending`, releases any designation and parks the thread
role-free through `client_debug_stop_park`. That park sets `rpc->stop_parked`
under `c->lock` for its whole duration. The handoff and the owed-tag check read
that flag, which is exact under the lock, and no longer read stop flags at all.
On resume the loop re-runs, so a stopped waiter re-elects itself when nobody
reads. The syscall is still preserved: the thread parks mid-call in the client
and continues from there. Plan 9 has no counterpart because it stops a process
only at `procctl` points, never inside a kernel sleep; the client's park is the
nearest thing to one, a point where the client knows the thread is stopped.

**The seam-90 amendment (2026-10-06, as-built; ARCHITECTURE 8.8.1.1).** The
frame-atomic design above is retired: a stop unwinds the elected reader at any
byte. The reason it existed is gone. Since `loom-mc` the partial frame is the
client's (`c->rx_got`), and every exit of the frame reader leaves the bytes it
has read for the next reader, which resumes there. So the FIRST fix that "Why
frame-atomic" rejects (set `stop_unwinds` for the whole recv, a plain unwind) is
now the design: `reader_recv_frame` sets `stop_unwinds` with `stop_no_park` at
entry and clears both at exit, and `do_reader_recv_frame` no longer touches the
latch. Mechanism 0's block-through, the detour's fall-through for
`stop_no_park` with `stop_unwinds` clear, is deleted, and so is
`thread_reader_blocks_death`, which applied the same rule to death and to a
caught note. `stop_no_park` keeps one job: it marks the reader's recv, so the
caught arm latches `note_unwound` for it and the pipe read knows whose wait it
is. Mechanisms 1 to 3 and the waiters-and-stops amendment are unchanged: a
mid-frame stop takes exactly the path a boundary stop took, and the reader
that resumes after it may be the stopped thread itself, a survivor, or the
waiters' pump. Block-through was bounded only by the server: a reader whose
server stopped inside a frame kept waiting for the rest, so its Proc never
finished stopping (a debugger's stop or a `^Z` did not take) until the server
died (`seam-90-hung-server`, closed).

### 5c.7 As-built — the #95 focus-thread (multi-M breakpoint inspect)

8c-1 did attach + inspect only; 8c-2 (5c.2) made a multi-M target
*fully-stoppable*. But the FIRST `continue` past a `break` on a real Go target
exposed a deeper gap the whole 8a/8b/8c-2 design carried silently: the debug-fs
(`devproc_build_regs`/`apply_regs` + the step verb + the 8b `kstack`) read only
the **head** thread (`target->threads`, the newest thread). A hardware breakpoint on a
multi-M Go target fires on whichever M runs the migrated goroutine — **not** the
head — so `/proc/regs` reported the head M's PC (not the bp), the debugger
(Ambush/Delve) could not attribute the stop (`FindBreakpoint(pc)` missed →
`CurrentBreakpoint` nil → pkg/proc's `Continue` fell to its `just repeat`
default), and `continue` auto-resumed forever (ground truth: 8199 `start`+fire
pairs, 0 step-over, kernel + Go-side instrumented, on `ambush exec
/ambush-child`). The `/debug-child` (8a-2b) is single-threaded native, so it never
exercised this — its bp fires on its only thread, which *is* the head.

**The fix (Option A, user-voted): the debug-fs FOCUSES the stop-triggering
thread.** `struct Proc.debug_focus_thread` (proc.h, @328) is the M whose frame the
debug-fs reports; `NULL` = main (the manual-stop / attach default; the head until
F-4, below). Every `bp` /
`step` / `wp` EC fire routes through **one** path — `proc_debug_fault_stop`, from
`hwdebug_{breakpoint,singlestep,watchpoint}_from_el0` — so setting it there to
`current_thread()` (under `g_proc_table_lock`) focuses the firing M uniformly, and
a `step` re-focuses on its own EC 0x32 (which re-enters `fault_stop`).
`proc_debug_resume` clears it. `devproc_focus_thread(target)` validates the
pointer is still a live thread of `target` (else main) under the lock; the four read
sites use it, so regs + kregs (`tpidr_el0` → Delve's goroutine recovery) + kstack
+ step report the firing M **coherently**. A single-threaded target has
`current_thread()` == its only thread, so 8a-2b + attach + the 8b settled-thread kstack are
byte-behaviour-unchanged.

**Soundness.** No UAF — the load-bearing reason is the **`g_proc_table_lock`
pin**, not the fully-stopped gate (#95-audit F1): reap does `proc_unlink_child`
under GPTL *before* the lock-free `thread_free` loop, and `proc_for_each` walks
the kproc-rooted children tree, so a still-reachable target has not been unlinked
→ none of its threads is freed; `devproc_focus_thread`'s in-list validation then
rejects any stale/foreign pointer (that validation is the safety net — the 8b
settled kstack drops the fully-stopped gate, so it is not the net). The
fully-stopped gate is an *additional* property of the mem/regs/kregs/step readers.
A set focus is always `current_thread()` of the debugged Proc — guarded at the
store (`ct->proc == p`, #95-audit F2); any stale/mismatched pointer falls back to
main. The set (`fault_stop`, under the lock) / clear (`resume`, `__atomic`) / read
(the 4 walk_cbs, under the lock) are consistent. **No new §28 invariant** — I-39 holds
(it only refines *which* stopped thread's frame crosses, gated identically);
`debug_stop.tla` + `debug_step.tla` are frame-reporting-agnostic and unchanged
(re-verified GREEN). Validated by the focused 8c-2-#95 Fable holotype + the
`/ambush-probe` stage-C E2E (the durable multi-M regression — break + continue +
bt/print at a HW bp on a multi-M Go target; it loops 8199× without the fix) +
1138/1138 + boot OK + the SMP gate. This unblocks 8c-4. As-built:
`docs/reference/134-debug-fs.md` (the "8c-2 #95" section); closed list
`memory/audit_8c2_95_closed_list.md`.

**Refinement (thread-model C7a, 2026-10-21; the Fable thread-model review's F-4):
the fallback is main, never the head.** `p->threads` is head-inserted, so the head
is the *newest* thread, not the oldest, and its tid is not the pid (tids come from
one kernel-wide counter). A thread that has exited stays at the head, EXITING,
until a live peer reaps it (`proc_reap_exited_threads`) -- in a stopped target,
for the whole stop, and `devproc_all_threads_parked` skips it. (Since
thread-model C1, 2026-10-22, the resume path of its last switch-out frees it,
so it stays at the head only while it finishes on its CPU; the rule below
covers that window.) Taking the head
made a manual stop of a Go target whose newest M had exited read `regs` /
`fpregs` / `kregs` as -1, and made `step` arm the dying thread: the step never
fired and the resume let the target run free. So `devproc_focus_thread` now
returns the focus only while it is a live thread of the target, else **main** --
the oldest thread not exiting (`proc_main_thread_locked`, the same definition
the caught-note pick uses; Linux's `/proc/<pid>/` is likewise the thread-group
leader) -- and NULL when every thread is exiting, which every caller refuses.
Neither arm returns an EXITING thread, because `apply_regs` and `step` have no
EXITING gate of their own. The per-thread `/proc/<pid>/thread/<tid>/` layer, which
lets the debugger choose, is §5h. Regressions: the focus-selection leg of
`devproc.debug_stop_start_resume` (every arm) and the F-4 leg of `devproc.debug_regs` (read, write and an exited
focus through the real regs path).

### 5c.8 The one wait that a stop does not end (2026-12-28, LARDER-DESIGN 12.2)

5c.2 parks a sleeper where it stands because a sleeper holds no lock. A thread that sends a file's held bytes to
the server holds something else: the file's one flusher's place. Everybody who writes to the file or looks at it waits for
that flush, and so may the session's closer, with every close and every timed save behind it. None of
them belongs to the program that was stopped. Parked there with its Twrite in the air, a program under Ctrl-Z would hold
them until somebody typed `fg`.

So a stop waits for the flush. `Thread.stop_held` is set around the writes of one run and nothing else
(`wb_flush_try_locked`), and `thread_stop_requested` answers no while it stands. Three places ask it: the stop detours of
`sleep` and `tsleep`, and the 9P client's own park (`client_stop_pending`). The stop's wake finds the thread; it looks, and sleeps
on. It parks at the first sleep behind the flush, or at its return to EL0. Linux does the same: it waits for writeback in a sleep that no
signal ends, so a SIGSTOP takes effect behind it.

**A call of many steps parks between two of them.** Behind a flush there need not be a sleep: a big write goes in steps, each may be
held, and with no memory for a stage of 128 KiB each is 4 KiB. Every 64th fills the run and flushes it, the stop put off once more,
up to 2 GiB. So the loop over the steps (`spoor_rw_user`) looks for a stop where it looks for a death, and parks there with nothing
in hand but its reference to the file. Continued, it moves the rest: a program sees no short write for a Ctrl-Z.

- **How long.** As long as the server takes to answer for one run, at most 256 KiB (12.2's cap); an operation of another open can land
  the runs of several holders, and waits for each. A server that does not answer keeps the stop from settling. A `waitstop` waits that
  long, and so does the write of `stop` itself, in a sleep that no caught note ends: only a kill ends it, the target's or the
  debugger's. Any program can bring that about with a server of its own; it gains nothing that `SYS_SET_TRACEABLE(0)` does not give it
  openly. A kill of the target ends the flush's waits at once (I-24), and the run stays held for the close to send.
- **What it costs a debugger.** The debugger of a file server that has stopped it cannot stop that server's clients inside a flush
  until it continues the server, or kills them.
- **What it does not touch.** The predicate is about one thread. `proc_stop_requested` is unchanged, so the Proc counts as stopped only
  when this thread has parked, and no debugger reads its registers before.
- **The model.** 5c.2 rests on a stop that wakes every sleeper, and this is a sleeper that a stop does not move. `specs/debug_stop.tla` has it
  by itself (`Flushers`: the states `flush` and `step`): the stop settles if the server answers (`debug_stop_flush`), a kill and all of the
  safety need no answer (`debug_stop_flush_silent`), and a call that looks for no stop between two flushes never settles
  (`debug_stop_buggy_call_steps_past_stop`).
- **Cancelling the write instead** (Tflush, as a caught note does) was looked at and left: the wait for the Rflush holds the same place,
  and it could not be stopped either.

Witnesses: `rendez.a_held_stop_parks_no_sleep`, `p9_closer.a_stop_waits_for_the_flush`,
`sys_prw.a_long_call_parks_for_a_stop`.

---

## 5d. EXITKILL — die-with-launcher (the launched-target death-release)

Designed 2026-07-23 (user-voted "Kernel EXITKILL on gfx-4, full treatment"). The
I-39 NoStrand liveness (§3, §5c) resumes a target when its debugger detaches or
dies — *provably never strands a stopped quarry*. That is correct for an
**attached** target: it existed before the debugger, so on the debugger's death it
should keep running. It is **wrong for a debugger-LAUNCHED target**: a program the
debugger `exec`'d has no independent existence — it is the debugger's child — and
on the debugger's death the Plan 9 resume orphans it to init, where it runs
forever. This is the `PTRACE_O_EXITKILL` distinction: a tracer-launched tracee dies
with its tracer; a tracer-attached one is released.

**The concrete leak.** `/ambush-probe` stages C (`ambush exec /ambush-child`) and D
(`dap-selftest`) launch a Go debuggee. Both stages issue the graceful `kill` on
exit — stage C via the terminal's `handleExit` → `Detach(true)` → `ctlWrite("kill")`,
stage D via `DisconnectRequestWithKillOption(true)` (both **stock Delve**, traced
end-to-end). But when the debugger dies **without** completing that graceful kill —
a blocked `cmd.Wait()` on a slow kill, the probe's own 18s-timeout `amb.kill()`, a
crash — the ctl fd closes with the target still parked, and
`devproc_debug_release_cb` `proc_debug_resume`s it: the child is resumed and
orphaned (the HVF-idle ~6.6% debuggee leak). The userspace debugger *cannot* close
this: the resume fires on the fd-close, i.e. on **any** debugger-death mode. Only
the kernel — which owns the ctl-fd-close release — can guarantee die-with-launcher.

**The mechanism.**

1. **The mark.** A per-Proc `Proc.debug_exitkill` (a bool in a pad slot near
   `debug_stop_req`; no struct growth) records "this target was launched by its
   debugger — kill it if the debugger dies." Set once, cleared with the slot.
2. **Setting it.** A new ctl verb, `exitkill`, sets `debug_exitkill = true`,
   owner-gated exactly like `stop`/`start`/`step` (`target->debug_owner == c`, under
   `g_proc_table_lock`). The debugger sends it right after attaching a child it
   spawned (`native.Launch`: `attach` → `stop` → `exitkill`). An attached target is
   never marked. Best-effort on the ambush side: a failed mark loses only the
   death-safety-net (the graceful `kill` still fires) — it never fails the launch.
3. **Honoring it.** `devproc_debug_release_cb` (the ctl-fd-close release, reached on
   debugger death via `devproc_close` + the #68 last-thread-out handle close)
   branches: an `exitkill`-marked **ALIVE** target is `proc_group_terminate`d
   ("debugger exited") instead of `proc_debug_resume`d. The `#811` death cascade
   wakes the debug-parked threads; each hits the EL0-return die-check (death wins
   over the stop) and terminates; the last out becomes ZOMBIE and is reaped by init.
   `proc_group_terminate` is safe under `g_proc_table_lock` (the `devproc_kill_walk_cb`
   precedent: it takes only torpor / rendez / cs locks, all below it), and the ALIVE
   guard mirrors the kill verb — a dying/ZOMBIE target falls to the (magic-guarded,
   dying-safe) `proc_debug_resume`.
4. **The explicit-detach carve-out.** Only the *implicit* death-release honors the
   mark. The explicit `detach` verb clears `debug_exitkill` and resumes — a debugger
   that types `detach` is deliberately choosing to leave the target running (it
   would send `kill` to terminate instead). `attach` also clears it (a fresh slot
   starts unmarked). Both the `exitkill` set and the release run under
   `g_proc_table_lock`, so there is no set-vs-release race.

**Invariants.** NO new §28 invariant — this refines I-39. `NoStrand`/`EventuallyResumed`
is unchanged for an attached target (it still resumes). `StopImpliesOwned` holds: the
exitkill branch explicitly clears `debug_stop_req` + `debug_focus_thread` **after** the
terminate (self-audit SA-1 — `proc_group_terminate` does NOT itself clear the stop
flag; ordered after so `gflag` is the wake the parked threads act on, no resume-window;
matches the spec's exitkill `ReleaseSlot` `sflag'=FALSE`). `DeathWinsOverStop` is
exactly the mechanism the terminate relies on. The new obligation is
`EventuallyLaunchedDies` (§6): a launched (`exitkill`) target whose debugger dies
without an explicit detach eventually dies. The buggy cfg `exitkill_ignored` (the
pre-fix always-resume) is its executable counterexample.

**The precise trigger (audit F1).** The release-cb runs on the *target* and cannot
observe the debugger's liveness, so it terminates a marked ALIVE target on **any
ctl-fd close without a prior `detach` verb** — debugger *death* (the load-bearing #68
close-at-exit leak scenario) OR a *live* debugger's bare `SYS_CLOSE` of the fd. Both
have the identical outcome (terminate a marked launched child), the live-bare-close is
unexercised (ambush always sends `kill`/`detach` first) and sound (within the
debugger's slot authority — it can already `kill` the target), and `debug_stop.tla`
abstracts it as the `~dbg_live` case (the same-outcome documented modeling boundary at
`ReleaseSlot`). An explicit `detach` clears the mark, so a launched target survives a
release **only** via an explicit detach.

**Why not the ambush side.** The ambush debugger already kills on exit (both stages,
stock Delve). Adding a second kill there is redundant, and no userspace change can
cover the abrupt-death modes (the resume is the kernel's ctl-fd-close reaction).
The correct fix is the kernel refinement; the ambush half is only the one-line
`exitkill` mark so the kernel knows *which* targets are launched.

---

## 6. `specs/debug_stop.tla` (spec-first, model-first)

Written and TLC-green BEFORE the 8a-1 impl. Models the stop/continue/step state
machine and its composition with the death path. Target invariants:

- **NoLostStop** — a stop request set before a thread reaches the checkpoint is
  observed there (register-then-observe at the tail; the I-9 shape).
- **DeathWinsOverStop** — a thread with `group_exit_msg` set DIES rather than
  parking on the debugger rendez; a concurrently-flagged death during a
  stop-resume still terminates the thread (the tail's die-check precedes the
  stop-check, and resume re-runs it). A latched interrupt is not death: it waits
  until the stop clears (§5g).
- **NoEL0AfterStopped** — a stopped thread executes no EL0 instruction until
  resumed (it parks before the `eret`), and executes exactly one on `step`.
- **ExactlyOnceResume** — a resume wakes each parked thread exactly once; a
  double `start` / a `start` racing a `detach` / a `start` racing the target's
  death does not double-wake, lose a wake, or resume a dead thread.
- **NoStrand** — the stop is bounded by the ctl-fd-owned slot: releasing the slot
  (explicit `detach` OR ctl-fd close OR debugger death via #68 close-at-exit)
  provably resumes the target (a liveness witness: `EventuallyResumed`).
- **EventuallyLaunchedDies** (5d, the EXITKILL refinement) — a debugger-LAUNCHED
  (`exitkill`-marked) target whose debugger dies without an explicit detach
  eventually DIES (die-with-launcher): the release-cb `proc_group_terminate`s it
  rather than resuming-and-orphaning it. The buggy cfg `exitkill_ignored` (the
  pre-fix always-resume) is the counterexample. Refines NoStrand — for a launched
  target "not stranded" means dead, not resumed (and `EventuallyResumed` still holds:
  dead is not stopped).
- **StopImpliesOwned** (8a-2 SA-1) — the per-Proc stop flag is set only while a
  debugger owns the slot; the EC-path fire (`proc_debug_fault_stop`) delivers
  under `g_proc_table_lock` gated on `debug_owner != NULL`.
- **EventuallyStopSettles** (8c-2, 5c above) — once a stop is owned, the target
  eventually settles (all parked/dead, or the stop cleared); the stop-of-a-sleeper
  guarantees the halt completes even when a thread is blocked in an indefinite
  sleep.
- **NoEL0WhileHeld**, **EventuallyHoldResolved** and **BirthWaitReleases** (the
  birth hold, §5f) — a held child runs no EL0 instruction before its hold is
  converted-and-resumed or released; it is eventually converted, released or
  dead (dead when its spawner dies holding it); and a held spawn eventually
  returns.
- **NoEretIntoDeath** (§5f) — neither park proceeds to EL0 once a group
  termination is published: an action property on both parks' proceed step,
  which re-reads death after its wake condition.
- **ParkEndsOnlyInDeath** (§5g) — a thread leaves a park for `dead` only once
  group death is published: a latched interrupt ends no parked thread.
  (§5f's LatchedHeldChildEnds is retired with it.)
- **SpawnReturnsAfterBirth** (§5g) — a held spawn returns only once its child
  is released or dead: a latch on the spawner does not end the birth wait.

Buggy cfgs (each a minimal counterexample on its named invariant): `park_before_die`
(stop-check ordered before the die-check -> DeathWinsOverStop), `lost_stop`
(observe-before-register at the tail -> NoLostStop), `double_wake` (resume without
the single-waiter discipline -> ExactlyOnceResume), `strand_on_debugger_death`
(the slot not released at ctl-fd close -> NoStrand), `fault_stop_ungated` (the EC
fire sets the flag without the owner gate -> StopImpliesOwned), `stop_skips_
sleeper` (the v1.0 Plan 9 non-preemptive stop leaves a sleeper asleep ->
EventuallyStopSettles, the 8c-2 multi-thread-stop seam), and `exitkill_ignored`
(a debugger's death resumes the target it launched -> EventuallyLaunchedDies,
§5d). The birth hold (§5f)
adds `held_runs_free`, `convert_clears_first`, `no_death_recheck` and
`birth_latch_erets` (-> NoEL0WhileHeld), `orphan_hold_strands`
(-> EventuallyHoldResolved), `birth_wait_unwoken` (-> BirthWaitReleases),
`no_death_recheck_tail` (-> NoEretIntoDeath: the tail park's twin of the death
re-check the held cfg found), and `birth_latch_rerun` (-> LatchedHeldChildEnds:
the masked re-run audit round 1 found; both retired by §5g). The stay-stopped
rule (§5g) adds `tail_latch_erets` (the tail's park leaves on a latch -> NoLostStop),
`latch_ends_stop` (a park ends its Thread on a latch ->
ParkEndsOnlyInDeath) and `spawner_latch_returns` (the held spawn's birth wait
returns on the spawner's latch -> SpawnReturnsAfterBirth). A flush under a stop (§5c.8) adds
`call_steps_past_stop` (between two flushes a call looks for a death alone) and `server_silent` (no fault of the kernel:
the server never answers), both -> EventuallyStopSettles. `specs/check-debug-stop.sh`
runs every cfg and judges each buggy one by the name of the property TLC reports.

The model pins the impl sites (the tail stop-leg, the delivery cascade, the
ctl-fd-close resume); `specs/SPEC-TO-CODE.md` records the action<->site mapping.

---

## 7. Capability + ownership realizations

### 7.1 `CAP_DEBUG` (three header edits, zero devcap.c)

1. `caps.h`: `#define CAP_DEBUG (1ull << 10)` (the next free bit).
2. `caps.h`: add `CAP_DEBUG` to `CAP_ELEVATION_ONLY` (rfork strips it; the
   `CAP_ALL & CAP_ELEVATION_ONLY == 0` assert stays green without touching the
   `CAP_ALL` pin, since elevation-only bits are excluded from `CAP_ALL` by
   design).
3. `devcap.h`: add `CAP_DEBUG` to `CAP_GRANTABLE_CLEARANCE` (the `⊆
   CAP_ELEVATION_ONLY` static_assert stays satisfied).

The existing 32-byte clearance grant path
(`cap_register_clearance_grant_for_writer` -> `proc_become_legate`) conveys any
subset of `CAP_GRANTABLE_CLEARANCE` with no new devcap.c — the register-gate and
redeem-subset checks are mask-driven. So a dev session's debugger acquires
`CAP_DEBUG` via a corvus-mediated, scope- and time-bounded legate, exactly as
`CAP_KILL`/`CAP_DAC_OVERRIDE`/`CAP_CHOWN` do today.

### 7.2 Handle-lifetime-tied stop ownership

The one-debugger-per-target slot (`Einuse` on a second `attach`) is owned by the
open debug ctl fd. The resume-on-release is structural, not a reaper:

- Explicit `detach`, or ctl-fd `close`, releases the slot -> resume + clear all
  installed bp/wp for the target.
- **Debugger death** closes its handle table — and since #68/#926, a
  multi-thread or killed debugger closes its handles at EXIT (last-thread-out),
  not only at reap. So a debugger that crashes mid-stop releases the slot at its
  own exit, and the target resumes. Strand-freedom composes with the death-path
  work I just landed — no new backstop needed.

This is the Zircon suspend-token property (close = resume) realized on the Plan 9
`p->pdbg`/ctl-fd shape, on our handle table. (A dedicated `KObj_Debug` token with
refcounted multi-stop is the v1.x generalization; v1.0's one-per-target needs
only the ctl-fd-owned slot.)

---

## 8. Composition with the death path (#811 / #68)

The stop machinery sits ON the most bug-prone lineage in the tree, so the
composition is load-bearing and prosecuted hard:

- **Death always wins.** The tail orders the stop-check AFTER
  `el0_return_die_check`, and a resume re-runs the die-check after unpark, so a
  target that is group-terminated while stopped DIES rather than resuming to EL0
  (`DeathWinsOverStop`). An interrupt to a stopped target waits for the stop to
  clear (§5g).
- **A stop never unwinds a syscall.** Unlike death (`SLEEP_INTR`), a stop is
  observed only at the EL0-return tail, never inside `sleep()`/`tsleep()` — so a
  syscall in progress completes (or the thread stops at its next checkpoint),
  preserving in-kernel invariants.
- **The stop-park obeys the on_cpu protocol.** A stopped thread is inspected only
  after `on_cpu==false` (the #788 spin); the debugger never reads a frame/ctx
  being written by an in-flight `cpu_switch_context`.
- **Never park in the #68 close windows.** The `exits()` / `thread_exit_self`
  unlock->close->relock->recount-assert windows require the thread RUNNING and a
  stable live-peer count; the stop-leg lives at the EL0-return tail, outside any
  `g_proc_table_lock` hold, so it cannot trip
  `extinction("... peer appeared during handle close")`.
- **`kproc` is never debuggable** (special-cased before the gate, as kill is);
  the session/console-owner and `PROC_FLAG_NOTRACE` seams (e.g. login forbids
  debug-attach for its session Proc) are honored.
- **`PROC_FLAG_NOTRACE` has two routes in, and the spawn-time one is the load-
  bearing one.** `SYS_SET_TRACEABLE(0)` lets a Proc seal itself; `SPAWN_PERM_SEAL`
  ((U) F1) lets its spawner seal it before its first EL0 instruction. The
  difference matters wherever the thing being sealed shares a principal with a
  potential attacher -- login's per-user home proxy, which holds `CAP_TCB_DIAL`
  and a live transport to the system store while running AS the user. A self-seal
  leaves that proxy attachable for the window between exec and the call, and the
  same-principal Proc that could take the window is ordinary (a second login, a
  backgrounded process from a prior session). So for a service spawned as the
  user it serves, treat the self-call as insufficient by default.
- **The host owner pays for this, and that is the accepted price.** NOTRACE is
  refused AHEAD of both authority axes, so `CAP_HOSTOWNER` loses `mem`, `regs`,
  `wait` and the section-5b `kstack` settled-thread inspect on any sealed Proc --
  including login's home proxy, where it had them before. That is the cost of
  choosing a FLAG over a capability-keyed refusal, and it is the right cost for
  the (U) boundary (a capability-keyed refusal would be re-openable by anything
  that can obtain the capability), but it means "why is the user's home hung?" is
  no longer answerable from `/proc` on the proxy. `kill`, `suspend` and `resume`
  are unaffected -- `devproc_kill_authorized` has no NOTRACE term.
- **The seal does not cross `fork`, and the holder must therefore not fork.**
  `rfork_internal` deliberately does not copy `proc_flags`, while the fork shape
  copies the whole handle table -- so a sealed Proc that forks yields a child that
  is same-principal, UNSEALED, and holding the parent's handles, including any live
  transport the seal existed to protect. Nothing enforces this; it holds today only
  because stratumd's client role never forks or execs. Any future sealed service
  must either avoid forking or the inheritance rule must change (an open design
  item: whether `NODUMP|NOTRACE` should be the two `proc_flags` bits that DO
  inherit, which is a scripture change, since `proc_flags` inheriting nothing is
  currently stated flatly).

---

## 9. What 8a is NOT (scope fences)

- **NOT the debugger product.** `dlv`'s `proc_thylacine` backend (8c), `gopls`
  (8d), the Nora plugin architecture (8e), the Kaua debug UI + run-pane (8f), and
  the superpowers (8g) are later sub-stages; 8a defines only the kernel
  primitives they drive.
- **NOT kernel self-debug.** Debugging EL1 (breakpoints in kernel code, stepping
  the kernel) needs `KDE=1` + `PSTATE.D=0` windows and must account for the
  #713/alternatives all-DAIF regions — a genuinely harder surface, deferred to a
  post-8 stretch (it is what makes superpower #4, kernel-aware post-mortem,
  fully live; the cross-boundary *stack walk* — 8b — does NOT require it).
- **NOT time-travel.** Record-replay reverse-step is Stage 9 (GO-IDE-DESIGN §9),
  deferred.
- **NOT the DWARF plumbing.** Shipping the host `.elf` kernel DWARF + wiring
  userspace DWARF to the backend is 8b; 8a builds the on-target-symtab stack walk
  and the mem/reg primitives DWARF resolution reads.

---

## 10. Sub-chunk plan + cadence

- **8a-1a** — `specs/debug_stop.tla` (clean + buggy cfgs, TLC-green, model-first)
  + the SPEC-TO-CODE reservation.
- **8a-1b** — the debug-fs files + the I-39 gate + `CAP_DEBUG` (the 3 header
  edits) + the ctl verbs (`attach`/`stop`/`start`/`waitstop`/`detach`) + the
  handle-lifetime-tied slot + the stop-at-checkpoint SM (the tail leg + delivery)
  + cross-Proc mem/regs + the exposed unified stack walk. Validated against the
  spec.
- **8a-1c** — the focused 8a-1 audit (I-39 the centerpiece; the death-path
  composition; the cross-Proc walk lifetime; the SMP stop delivery) + the SMP
  gate + the kernel tests + docs (`docs/reference/NN-debug-fs.md`).
- **8a-2a** — the empirical HVF-debug verify on the dev host (a boot probe that
  arms a `DBGBCR` and confirms the EC delivers to guest EL1). If HVF fails,
  8a-2 tests run TCG-only (design unchanged).
- **8a-2b** — `hwfeat.c` DFR0 enumeration + OS-Lock unlock + the DBGBCR/BVR/WCR/WVR
  programming + `MDSCR.MDE` + the EC routing + single-step (SS machine) + the
  step-over-breakpoint dance + per-thread register install (the scheduler hook).
- **8a-2c** — the focused 8a-2 audit (the per-thread install SMP race; the EC
  routing; W^X/I-36 preservation; the step-over dance correctness) + the SMP gate
  + the HVF+TCG boot proofs + docs.
- **8b-1a** — scripture (this pass): the DEBUG-FS §5b design (the settled-thread
  kstack inspect + the I-39 refinement §5b.2 + the DWARF-defer-to-8c) + the ARCH
  §28 I-39 text. No code.
- **8b-1b** — relax `/proc/<pid>/kstack` from `fully_stopped` to the settled-thread
  gate (`on_cpu==false` + non-EXITING; a `running` marker on `on_cpu==true`), I-39
  authorization + kproc-refuse unchanged; the kernel test (settled non-stopped ->
  walks; running -> marker); `debug_stop.tla` re-verified UNCHANGED (the read is a
  gate condition, not an SM transition). The §25.4 prosecution row + the CLAUDE.md
  mirror join here (the reserved-surface pattern).
- **8b-1c** — the in-guest proof (`usr/stack-probe`, boot-fatal): (B) a child
  blocked in `torpor_wait`-forever, its `/proc/<pid>/kstack` read owner-authorized
  WITHOUT a debug-stop -> a named blocked kernel frame; (A) the cross-boundary
  stitch on a debug-stopped child (user `regs.pc` [TTBR0] ++ `kstack` [named
  TTBR1] -> both halves present + classified). Kernel-byte-unchanged (consumer).
- **8b-1d** — the focused 8b audit (the settled-thread read's memory-safety +
  the `g_proc_table_lock` lifetime pin + the best-effort-consistency contract +
  no-new-stop-race) + the SMP gate + `docs/reference/134` §8b.
- **8c+** — `dlv`'s `proc_thylacine` backend (which ships kernel DWARF — the
  consumer + the reader arrive together), `gopls`, the Nora plugin, the Kaua UI,
  the superpowers, the whole-arc audit.

Each audit-bearing sub-chunk gets a focused Fable-5-max `holotype-reviewer` round
+ a concurrent self-audit + the SMP gate, per the standard cadence. The audit
row for this surface is CLAUDE.md + ARCH §25.4 (§11 below).

---

## 11. Prior-art grounding

- **Plan 9 devproc** (the lineage-correct shape): debugging-as-files —
  `/proc/<pid>/{ctl,mem,regs,fpregs,kregs,wait,text}`, run-control verbs
  (`stop`/`start`/`startsyscall`/`waitstop`/`hang`), stop-at-checkpoint (not
  preemptive), one-debugger-per-target (`p->pdbg` `Einuse`), and the load-bearing
  asymmetry we adopt: mem/reg WRITES require Stopped; reads are
  capability/ownership-gated. `acid` drives four orthogonal files (symbols from
  `text`, bytes from `mem`, control into `ctl`, stop-notify from `wait`) — no
  bespoke syscall.
- **Zircon** (the capability SOTA): the suspend-token / exception-channel
  property — "attached/stopped" is an explicit closeable handle, so a dead
  debugger provably cannot strand its target. We realize this as the
  ctl-fd-owned slot (close=resume), composing with #68 close-at-exit.
- **Why not ptrace**: it conflates run-control, signal delivery, and
  parent-child ownership into one pid-keyed, signal-mediated API with no explicit
  handle — hence the per-thread-not-per-process fan-out, the ATTACH/SIGSTOP race
  (`PTRACE_SEIZE`), run-control-on-signal-delivery, and tracer/tracee
  re-parenting. We design each as an explicit closeable capability over an
  explicit checkpoint.
- **Delve** (the 8c consumer, informs 8a): wants a native ptrace-equivalent
  backend (mem R/W + reg R/W incl. TLS for the Go `g` via `TPIDR_EL0` +
  attach/detach/continue/step + thread-enum + wait-with-stop-reason). Software
  breakpoints are free over mem R/W in general — but FORBIDDEN here (I-12/I-36),
  so the backend routes breakpoints to the 8a-2 HW path. A GDB-stub server is not
  cheaper (needs the lldb dialect + Delve patching). `dlv dap` gives Nora a
  native DAP frontend; DWARF is required (Go default-on).

---

## 12. References

- `docs/GO-IDE-DESIGN.md` (the ratified charter; §8a = this focused pass; §3.1
  the kernel debug-fs sketch; §6 the I-39 provisional text this doc finalizes).
- `docs/GO-PORT-PLAN.md` §5 Stage 8 (the arc; Stages 4-6 the toolchain landed).
- `docs/ARCHITECTURE.md` §28 I-39 (the invariant) + §25.4 (the audit-trigger
  row) + §9.4 (`/proc`/devproc) + I-12 (W^X) + I-36 (REVENANT Image cache) +
  I-26 (cross-Proc kill, the gate analog).
- `docs/reference/101-halls.md` (the HX-2 symtab + fp-chain walker reused for the
  unified stack).
- `specs/debug_stop.tla` (the stop/continue/step SM; landed at 8a-1a) +
  `specs/SPEC-TO-CODE.md`.
- `kernel/devproc.c` (the host Dev), `kernel/include/thylacine/caps.h` +
  `kernel/devcap.c` (`CAP_DEBUG`), `arch/arm64/exception.c` (EC routing),
  `arch/arm64/vectors.S` (the EL0-return tail), `arch/arm64/halls.c` (the walker),
  `arch/arm64/hwfeat.c` (DFR0), `kernel/sched.c`/`proc.c` (the stop SM +
  delivery + the death-path composition).

---

## 13. Naming (held for signoff at the debugger product, 8c)

Per the CLAUDE.md naming discipline and GO-IDE-DESIGN §10, the debugger *product*
name (lead candidate **Ambush** — the breakpoint as the apex predator's trap,
lying in wait to take its quarry at the chosen instant, even across the kernel
boundary; alt **Vigil**) is held for the user's signoff when the `dlv`-backed
debugger lands (8c). The 8a *kernel surface* keeps the lineage-correct Plan 9
verb names (`stop`/`start`/`step`/`waitstop`/`attach`/`detach`) and descriptive
file names (`mem`/`regs`/`wait`) — the names readers expect from devproc; no
thematic rename is forced onto the kernel primitives.


## 5e. The settled-park predicate (#133)

`devproc_all_threads_parked` is the "is the target stopped" predicate every
stopped-only reader and the blocking `stop` wait share. Until #133 it tested two
things: the thread is registered on its `debug_rendez`, and it is not on-cpu.

**Both of those hold on a thread that is leaving the park.** `wake_rendez_waiter`
sets `state = THREAD_RUNNABLE` and `ready()`s the thread, but deliberately does
*not* clear `rendez_blocked_on` -- only the owning thread may clear it, so that
the #811 group-terminate cascade can read it under `wait_lock`. Between a
resume's `wakeup` and the thread actually being dispatched, the registration is
stale and the predicate lies.

The failure that surfaced it: a debugger that issues `start`, then `stop` again
before the resumed thread has been dispatched. The `stop` sets `debug_stop_req`,
`devproc_debug_wait_stopped` scans, finds the stale park, and returns at once --
so `stop`'s documented "blocks until stopped" is not true. The read that follows
lands after the thread has been dispatched and cleared `rendez_blocked_on`, but
before it has re-parked, and answers a bare EPERM. A caller cannot tell that from
a real authorization denial, which is why `debug-probe` treated it as fatal.

The fix is one more term -- `state == THREAD_SLEEPING` -- factored out as the
pure `devproc_park_state_is_settled(registered, on_cpu, state)`.

Three properties make it the right shape:

- **It only narrows.** The term can turn a TRUE into a FALSE and never the
  reverse, so nothing becomes newly readable. On a privilege surface that is the
  direction a change has to move in to be safe by construction.
- **It converges.** A RUNNABLE peer is dispatched, re-checks its cond, and (if
  the stop still holds) re-registers as SLEEPING. The caller's poll terminates.
- **It composes with the job-stop case.** A job-parked thread is SLEEPING, so a
  debugger stopping an already-job-parked target still reads fully-stopped
  immediately -- the property section 3 relies on.

The `step` path needed no change. It polls `devproc_target_fully_stopped`, whose
`debug_stop_req == 0` gate already rejects the stale window -- `proc_debug_resume`
clears the flag and the EC 0x32 handler re-sets it. A `stop` caller has no such
discriminator, because it *sets* `debug_stop_req` before it waits; the state term
is the one that serves both.

**No model change.** `debug_stop.tla` models an abstract parked state. The defect
was in the implementation's two-field *encoding* of that state, which admitted a
configuration the model does not have -- so the fix moves the implementation
toward the model rather than changing it, and the model stays the gate.

---

## 5f. The birth hold — a held spawn (the launch-race closure)

Designed 2026-09-29 (operator-voted: the shape is **spawn held**, and a held child
whose spawner exits first **is killed**). It lands the closure DELVE-PORT-DESIGN
8c-4 recorded as path (b), "if the entry race proves to bite in practice". It has.

**The gap, proven.** Launch path (a) spawns the program, attaches, and stops it,
and the child runs from its first instruction the whole time. `ambush`'s launch
opens seven `/proc/<pid>` files, attaches and stops; a small Go program can finish
its runtime start-up and enter `main` first. A breakpoint on a function the
program has already entered never fires when that function is a loop that never
returns to its entry, and `continue` waits forever. That is `/ambush-probe` stage
C's intermittent failure (seen 2026-09-22 and 2026-09-29):

- A launch loop recorded where goroutine 1 was when the stop landed. Of 640
  launches it fired 160/160 at 1 CPU, 160/160 at 4, and 159/160 at 8. The one
  hang found the child already idle in the loop's sleep, and its output matched
  the gate's failure byte for byte. None of the 639 stops that landed earlier
  failed to fire.
- A control pair then attached to a child idling in the loop: a breakpoint on
  the loop's entry hung 20/20, and one on the loop's head fired 20/20. Same child
  state, same kernel path; the only variable is whether the breakpoint address
  is executed again.

The kernel's breakpoint path is not at fault. The race narrows as CPUs are
added, because the child gets a CPU of its own while the debugger is still
opening files.

**Heritage.** Plan 9's `proc(3)` `hang`: a process that execs with the bit set
enters the Stopped state before returning to user mode, and `acid` starts
programs that way. The same shape is `POSIX_SPAWN_START_SUSPENDED` on macOS (the
image is loaded and the task suspended when `posix_spawn` returns),
`CREATE_SUSPENDED` / `DEBUG_PROCESS` on Windows, `PTRACE_TRACEME` plus the exec
stop on Linux, and the separate create and start of a Fuchsia process. Each one
stops the child after its image is loaded and before its first instruction, and
tells the parent it has.

**The voted shape.** A spawn flag asks for the child to be held. The child loads
its image and parks before its first instruction. A debugger attaches and stops
it through today's gates, and its stop takes the hold over. Rejected at the
vote: a spawn that returns an attached ctl handle (it mints a `/proc` handle past
the caller's namespace), and a `hang` verb on the spawner (a per-Proc mode that
any thread of a multi-threaded spawner can consume).

**The mechanism.**

1. **The ask.** `struct sys_spawn_args` claims its forward-compat slot at offset
   100 as `debug_flags`, with `SPAWN_DEBUG_HELD = 1 << 0`. Unknown bits are
   refused (-1), the unknown-bits rule. The struct stays 104 bytes, and every
   caller that zero-fills it is byte-identical. The slot was the last one; the
   record has since extended by tails that its `ext_flags` word announces
   (STALK-DESIGN 4.3, the spawned child's cwd), never by growing. The ask is ungated: a hold
   restricts only the spawner's own child and confers no access to it. Reading
   or controlling the child still takes an attach through the I-39 gate.

2. **The mark.** `Proc.debug_birth_hold` (a `u32` in the deliberate tail pad at
   @404) holds `BIRTH_HOLD_NONE`, `BIRTH_HOLD_UNBORN` or `BIRTH_HOLD_PARKED`.
   `rfork_internal` sets UNBORN under `g_proc_table_lock` in the same hold that
   publishes the child, as it does the debug taint, so no reparent, sweep or walk
   can see the child linked but unmarked. Every write is under
   `g_proc_table_lock`. It is never rfork-inherited, and a released hold is never
   set again.

3. **The synchronous return.** A held spawn returns only once the child has
   reached its birth park, is no longer ALIVE, has left the spawner's children
   list, or has had its hold released. The spawner parks on its own
   `child_waiters` exactly as the vfork park does (`vfork_await_release`: the
   waiter registered under `g_proc_table_lock` atomically with the scan that
   found the child still unborn; #811 unwinds it, for group death alone since
   §5g). The child's death wakes it for
   free (`proc_become_zombie_locked`), and every write to the mark wakes it too,
   under the lock, so no path out of UNBORN can strand the spawner. A job stop
   of the child alone ends the wait as well (2026-12-24): one that
   `SPAWN_EXT_JOB` put in front of the terminal can be stopped by its key while it
   loads its image. It then sleeps short of the birth park until it is continued,
   and the spawner, whose terminal it has, is the one to do that. Its hold stands,
   so once continued it still parks before its first instruction. **The pid then
   names an unborn child:** a debugger looks at the
   child's state, and continues it, before it asks for a stop, because a stop now
   finds no EL0 frame and takes the hold. That is so for every held child, not only
   for one with a group of its own: somebody can stop it by its pid. A child that is
   stopped with its spawner is continued with it, so that does not end the wait: `^Z` and `fg`
   while a debugger launches its target cost it nothing. For that the two must be
   stopped together. A spawner that catches the key, or holds it back, is not
   stopped by it, and its shell then has nothing to continue; so the child, whose
   default would be to stop, is passed over as well while it is UNBORN. It loads
   on, the spawn returns, and the spawner's handler decides with the pid in hand.
   Somebody may also resume one of the two by its pid (`/proc/<pid>/ctl`): a resume
   of the spawner wakes its wait, which finds the child stopped alone, and ends.
   Otherwise, when the pid
   comes back, the child's image is loaded and the child has executed nothing,
   which is the macOS contract. A late exec failure still reports as the child's
   exit status, as it does for any spawn.

   Why synchronous: an asynchronous return lets the debugger's stop land while
   the child is still inside `exec_setup`, where the 8c-2 detour would park it in
   a sleep with no EL0 frame. The stop would settle, and the debugger's first
   register read would return nothing. Waiting for the birth park closes that
   window for the launcher, at the cost of the spawner waiting while its child
   loads. The vfork park has the same consequence: a thread must not spawn held
   a child whose image is served by that same thread (a Proc that is the 9P or
   `/srv` server for the mount holding the executable). The child's load would
   wait on the server, and the server on the child, until the spawner is killed,
   which unwinds its wait and kills the child by the orphan rule.

4. **The birth park.** A held child does not take `userland_enter`'s shortcut.
   After `exec_setup`, its head thread enters `userland_enter_held`, which lives
   in `vectors.S` beside `thread_fork_trampoline` because it ends in the local
   `.Lexception_return`. It builds the initial EL0 frame below its current stack
   (ELR = the entry, SPSR = EL0t with DAIF clear, SP_EL0 = the user stack, every
   GPR zero), masks, and runs a **birth tail**: the ordinary EL0-return sequence
   with the park as its stop leg (preempt check, die-check, the park, then note
   delivery, §4.2). The park
   publishes `debug_trapframe` as that frame, so `regs`, `step` and `hwbreak`
   address the first instruction. It marks the child PARKED and wakes the
   spawner under the lock, then sleeps on its own `debug_rendez` while the hold
   or any stop owner holds it. Released, the thread leaves through `KERNEL_EXIT`
   from the frame, so a register written or a step armed while it was parked
   takes effect. A non-held spawn is byte-identical: `userland_enter` does not
   change.

5. **The hold is not a stop owner.** `proc_stop_requested` reads the debug and
   job flags (and, since §5g, the group's death), never the hold, deliberately.
   That predicate drives the `sleep()` detour and the 9P client's stop park
   (`client_stop_pending`). If the hold were in it, the unborn thread would park
   inside `exec_setup` wherever it slept, with no EL0 frame, and the spawner's
   birth wait would never be released. The hold is read in one place, the birth
   park, where the thread holds no lock and no reader role. So R2-F2's hazard (a
   flag the audited park machinery does not read) does not arise: the thread
   makes no syscall while held, so no syscall-time park ever needs to see it.

6. **Conversion.** The owner's `stop` on a held target delivers the stop as it
   always does (`proc_debug_stop_deliver` sets `debug_stop_req` and wakes the
   target's blocked threads) and only then clears the hold, all under
   `g_proc_table_lock`. The park's wake condition reads the hold first (ACQUIRE)
   and the stop flags after, pairing with that set-then-clear (RELEASE), so at
   every instant it sees at least one of them. The delivery's wake may rouse the
   parked thread, but it re-parks without leaving the birth tail, and the stop's
   own wait sees it settle (§5e). From here it is an ordinary debug stop,
   released by `start`, `detach`, the ctl-fd close or EXITKILL.

7. **Release.** The owner's `start` and an explicit `detach` clear the hold and
   wake the thread: each is the debugger's deliberate choice to run the child.
   The implicit release, the ctl fd closing without `detach`, leaves the hold in
   place: the hold belongs to the spawner, not to the attach slot.

8. **Death wins.** The park checks for group death at the top of every pass and
   again after its wake condition passes. `kill`, a group termination or the
   orphan rule wakes the parked thread, which dies at the first check. The second
   check catches a thread that is mid-pass when a release follows a terminate.
   The EXITKILL release terminates the group and only then clears the stop, and
   a `start` after a `kill` clears after the kill. A thread that passed the first
   check just before the terminate then reads the cleared flags. Both clears are
   RELEASE stores ordered after the terminate, so the ACQUIRE re-check sees it,
   and the thread dies without reaching EL0. The first draft had only the first
   check. The spec's clean held cfg found the gap. The tail's stop park runs the
   same loop, so the re-check closes the same window for an ordinary stopped
   thread. The park had one more way out, for a latched interrupt, which
   re-read death for the same reason (audit F8); §5g removed it.

9. **The orphan rule.** When the spawner becomes a ZOMBIE
   (`proc_become_zombie_locked`, beside the PTY-1f orphan rule), every ALIVE child
   whose hold is still set is `proc_group_terminate`d, with the message
   "launcher exited". The trigger is a hold not yet converted or released. A
   debugger that attached but did not stop has not taken the hold over, so that
   child dies with its spawner too. The same rule ends a child that was started
   with no root (`docs/BROWSER-IPC-DESIGN.md` 10.2), held or not.

10. **A latched interrupt at the birth park.** The park ignores it, as every stop
    park does since §5g: the held child stays held, and meets the note as it
    leaves the park, once it is released, or converted and resumed (the birth
    tail's notes leg follows the park). Until then the
    birth park ended the child with the note's name (`birth_park_terminate`),
    and the first draft of that re-ran the checkpoint in place, which spun with
    interrupts masked once note delivery declined a debugger-written stack
    pointer: the CPU was lost for good, and at `-smp 1` the machine (audit F1,
    2026-09-29).

**The ambush side.** go-thylacine grows `SysProcAttr{DebugHeld bool}`, which sets
`debug_flags`. ambush's native `Launch` sets it and orders its verbs `attach`,
`exitkill`, `stop`. A launcher that dies before its stop leaves its child to the
orphan rule, and after `exitkill` EXITKILL covers it, so no window leaves a
launched child running unowned. `ambush attach` to a running program is
unchanged: a breakpoint behind the program counter does not fire, as in every
debugger.

**Invariants.** No new §28 row. This is an I-39 refinement, as EXITKILL is.

- **NoEL0WhileHeld**: a held child executes no EL0 instruction until its hold is
  converted and the stop resumed, or the hold is released.
- **EventuallyHoldResolved**, the NoStrand analog for the hold: a held child is
  eventually converted, released or dead. When its spawner dies with the hold
  still set, the child dies.
- **BirthWaitReleases**: a held spawn eventually returns, because the child
  parks, dies or is released.
- **NoEretIntoDeath**: neither park proceeds to EL0 once a group termination is
  published. It is an action property on both parks' proceed step, and since
  §5g a park has no other exit.
- **LatchedHeldChildEnds** was retired by §5g: a held child with an interrupt
  latched stays held.

`StopImpliesOwned` is untouched. The hold is not a debug stop, and the
fully-stopped predicate still requires `debug_stop_req`, so no stopped-only read
or write reaches a held child before a debugger's stop.

**The spec.** `debug_stop.tla` gains the hold, the birth park, conversion,
release, the orphan rule, the spawner's birth wait and an interrupt latched on
the held child, with eight buggy cfgs (§5g retired one):

- `held_runs_free`: the birth park ignores the hold (NoEL0WhileHeld).
- `convert_clears_first`: conversion clears the hold before it sets the stop, so
  the park observes neither and the child runs (NoEL0WhileHeld).
- `orphan_hold_strands`: no orphan rule (EventuallyHoldResolved).
- `birth_wait_unwoken`: a release before the park does not wake the spawner
  (BirthWaitReleases).
- `no_death_recheck`: the park proceeds on its wake condition without the
  second death check, so a child dying with its launcher runs its first
  instructions (NoEL0WhileHeld).
- `no_death_recheck_tail`: the same omission at the tail's stop park, where a
  stopped thread erets into a dying group (NoEretIntoDeath).
- `birth_latch_erets`: the birth park's latch leg erets as the tail's did before
  §5g, so an interrupt runs a held child (NoEL0WhileHeld).
- `birth_latch_rerun`, retired by §5g with LatchedHeldChildEnds: the latch leg
  re-ran the checkpoint in place, and once note delivery declined a
  debugger-written SP the re-run never ended (audit F1).

**Tests.** Kernel tests cover the ask's validation, the mark and its lock-held
writes, the birth wait's predicate and wake sites, conversion, release, the
implicit-release carve-out and the orphan rule. A device witness spawns a program
held, waits, attaches and stops it, and reads its PC, which must equal the ELF
entry. It then sets a hardware breakpoint on the entry, starts the program, and
requires the breakpoint to fire before any instruction has run. The witness is
red on the old kernel (the flag is refused) and against each sabotage.
`/ambush-probe` stages C and D and `/dap-probe` launch held once the ambush side
lands.

**Scope.** Only a held spawn changes: `userland_enter`, `thread_user_trampoline`
and every other spawn are unchanged. No new ctl verb, no `/ctl/procs` change,
and no syscall number.

## 5g. A stopped thread and an interrupt — the stay-stopped rule

Designed 2026-09-30 (operator-voted: **a stopped thread stays stopped**, and only
`kill` ends it). It closes two defects found while the birth hold was built
(§5f), both older than it (OPEN-BUGS, 2026-09-29).

**The gap.** A note whose default action is to terminate, in the interrupt, tty or
pipe family (`interrupt`, `tty:quit`, `tty:hup`, `pipe`), arms a terminate latch
when nothing in the Proc catches it and the Proc does not read its own notes
(LS-5c, ARCHITECTURE §8.8.2; `pipe` since #237). Every sleep reads an armed latch,
in a family the thread has not masked, as a reason to unwind
(`thread_die_pending`). Five waits unwound for it, and none of them should:

- **The tail's stop park** left the park on the latch, so that the thread could
  eret and take the note at its next checkpoint. Only the synchronous and birth
  tails delivered notes then (`seam-el0-irq-tail-no-notes`, closed by #964 on
  2026-10-12), and a compute-bound thread
  re-entered only through the IRQ tail, whose stop check sent it into the park and
  straight back out. So a debug- or job-stopped thread that was sent an interrupt
  ran at EL0 with its stop still set. It never settled (§5e), so a debugger could
  neither read nor write it.
- **The nested sleeper park** (§5c.2) returned `SLEEP_INTR` on the latch. A
  stopped thread blocked in a syscall unwound and took the note while its Proc
  was stopped.
- **The birth park** ended a held child on the latch (§5f point 10).
- **The vfork suspend** and **the held spawn's birth wait** (§5f point 3)
  returned early on the caller's own latch. The latch is a wake hint, not a
  commitment: a peer thread that installs a handler or opens the notes fd clears
  it, and the waiter then returns alive. A vfork parent resumed while its child
  still ran on its stack, and a held spawn returned while its child was still
  loading.

**Heritage.** All three agree.

- Plan 9: `postnote` readies a process only when it is waiting on a Rendez, and a
  `Stopped` process is not, so the note waits until `start` readies it; `notify`
  runs `procctl`, where a stopped process parks, before it handles notes. `kill`
  written to the process's `ctl` is the exception: `procctlreq` readies a
  Stopped process with `Proc_exitme` (port/proc.c, port/devproc.c).
- POSIX (XSH 2.4.3): "While a process is stopped, any additional signals that are
  sent to the process shall not be delivered until the process is continued,
  except SIGKILL which always terminates the receiving process."
- Linux: `wants_signal` answers false for a stopped or traced task and any signal
  but `SIGKILL`, so `complete_signal` leaves the signal queued and never reaches
  its group-exit short cut, which in any case requires
  `sig == SIGKILL || !p->ptrace`: even a running tracee's fatal signal goes to its
  tracer. The research behind the vote said an untraced job-stopped process dies
  of a fatal signal. That read `complete_signal` without `wants_signal`: Linux
  keeps it stopped too. Linux's vfork wait is killable only, and a fatal signal
  to a vfork parent becomes a group exit when it is sent. Thylacine's latch can
  still be revoked after it is armed, so the parent waits for the release instead
  (point 4 below).

**The rule.** A stopped thread keeps its stop when an interrupt arrives. The note
stays queued and the latch stays armed, so nothing is lost and the note's
disposition does not change. Only group death ends a stopped thread: `kill`,
`SYS_EXIT_GROUP`, EXITKILL, the orphan rule, anything through
`proc_group_terminate`. When the stop clears, the thread takes the note at once:
the synchronous tail and the birth tail run their stop check before their note
delivery (§4.2), so the park returns straight into the delivery, where an
uncaught interrupt terminates the thread. Plan 9 handles the note right after the
stop in the same way, because `notify` runs `procctl` first. Since #964
(2026-10-12) the IRQ tail runs the same legs, so a thread it parked takes the
note there too, and a running compute-bound thread takes it at its next tick or
kick. (Until 2026-10-05 the notes leg ran
first, and a note that arrived during a stop waited for the next synchronous
entry; OPEN-BUGS 2026-09-30, closed by the operator's choice of stop-first.)

The rule is about a thread that has parked. An interrupt that reaches a thread
before its stop takes effect (still running, blocked in an ordinary sleep, or on
its way to the tail) is delivered as it always was, and may end the thread first,
as a signal pending beside a stop can in Linux.

**The mechanism.** One sleep, `sleep_death_only`: an ordinary rendez sleep that
unwinds for group death alone. A wake that reaches it for anything else is
absorbed: it re-checks its condition and sleeps again. The five waits use it:

1. **The stop park** (`el0_stop_park`), which the tail's stop check and the birth
   park share. It loses its latch exit: it returns only to proceed to the eret,
   or does not return.
2. **The nested sleeper park** (`proc_stop_sleeper_park`), which `sleep`,
   `tsleep` and `poll` detour into and the 9P client's `client_debug_stop_park`
   enters. When the stop
   clears, the outer wait re-checks as before: an ordinary one unwinds for an
   armed latch then, and the thread takes the note at its tail.
3. **The birth park.** A held child with an interrupt latched stays held.
   Converted and resumed, or released, it meets the note as it leaves the park:
   the birth tail parks before it delivers notes, so a note latched while the
   child is still loading waits for the park as well, and a child released with
   an uncaught interrupt pending exits before its first instruction.
4. **The vfork suspend** and 5. **the held spawn's birth wait**
   (`await_child_release`). The parent returns when the child releases it, or
   dies with its group. A latched interrupt waits for the return and is taken at
   the parent's tail. `cow.tla` models the suspend's release and not an
   interrupt, and is unchanged.

**Only a resume or death wakes a stop park.** Both stop parks sleep on the
thread's own `debug_rendez`, which nothing else sleeps on, so the walks whose
wake a park could only absorb pass a thread blocked there by: the latch's wake
(`proc_interrupt_terminate_wake`), a caught note's wake (`proc_caught_note_wake`),
and the wake a second stop sends to sleepers (`proc_stop_wake_sleepers_locked`),
since a stop changes nothing a stop park waits on. An absorbed wake is not free.
The thread runs for a moment in the kernel, a confirmed stop reads as unsettled
meanwhile, and the stopped-only surface (§5e) refuses the debugger until the
thread parks again; with the latch armed for the whole stop, every later post to
the group would repeat that. The resumes and the death cascade wake the parks
themselves. The parent suspends sleep on another rendez, which the latch's wake
does reach; they absorb it, and nothing reads them as stopped.

**Death wins in the exit close too.** The last thread of a dying Proc closes its
handles before the Proc becomes a zombie (`proc_close_handles_at_exit`), and
reads no death in its sleeps while it does (`exit_close_active`, #68 F1), so that
a write-behind flush or a service teardown can finish. Group death clears no
stop, so a Proc killed while stopped could park in its own exit close until the
stop cleared. Read from the code, that means a `kill` of a job stopped by Ctrl-Z
that holds a dirty 9P file leaves it alive until `tty:cont`, and a debugger that
kills its stopped target and waits for the exit before closing its ctl fd
deadlocks with it (OPEN-BUGS, 2026-09-30). A dying group is therefore never
asked to park: the park predicate `proc_stop_requested`, which every park site
reads, answers false once the group's exit message is published. A closer that
parked while its group lived (an exit through `exits()` honours a stop) leaves
the park when the group dies, because the death cascade's wake finds the
predicate false. The flags a stop set before the death stay set, because the
EL0-return tail reads them (the first point below). A predicate beats clearing
them at the terminate: it is false for good, whatever a stop path does after
the kill. A dying Proc is not stopped, and every reader that asks follows from
that:

- The EL0-return tail reads the owners' flags instead (`proc_stop_owned`). Its
  park checks death first, so a thread killed after the tail's die check still
  ends there, and does not eret.
- The 9P client's elected-reader handoff sends a dying owner's op to the F6
  bounce, as it does any dying owner's, and a dying closer keeps the reader role,
  so its flush gets its reply.
- `stop` and `waitstop` count a dying target as gone, and so does a single
  step's wait for the re-stop. Waiting for its closer to read as parked would
  last the whole close. `/proc/<pid>/wait` still waits for the exit.
- A dying Proc takes no new stop. The debugger's deliver and the job stop both
  refuse it, so no flag is set. `pty_stop.tla`'s `StopJob` and `StopDebug` are
  guarded so; `debug_stop.tla`'s stop is not, and the refusal refines it. The job
  stop refuses a Proc whose death is committed as well (ARCHITECTURE §8.8.2):
  the thread that will end it is between its look and its tail.
- A parent's wait reports neither a stop nor a continue for a dying child, even
  one latched before the kill. POSIX reports a child that is stopped, and
  Linux's group exit clears the stopped state and ignores a later continue. The
  latches stay set, and the child's zombie reports its death.
- The orphan rule does not count a dying member as stopped. POSIX asks whether a
  newly orphaned group has a stopped member, and a dying one will never need the
  cont, so the group's running members get no hup. `/ctl/procs` does not show a
  dying Proc as STOPPED either.

This restores DeathWinsOverStop (§6) and `pty_stop.tla`'s DeathWinsOverJobStop
in a region neither model reaches.

**An exec's claim reads the same way, for a while.** Once a thread's exec has
claimed the Proc (ARCH 7.3.3), every other thread is doomed and dies at its next
die check, and the execer waits for them. `proc_stop_requested` answers false
while the claim holds, so the doomed die instead of parking, and the execer's
wait does not park either. Parked, it would hold the exec until the stop
cleared, and the stopped-only surface would find a target whose one live thread
is parked and whose others are EXITING. Unlike a death, the claim ends: the swap
clears it, and the flags a stop set, before or during the exec, still stand. So
the new image parks at its first EL0 return, and `stop` and `waitstop` keep
waiting, and report the new image stopped. The delivers do not refuse an
exec-held Proc, and a parent's wait reports a latched stop as it does any other
stop. The mem/reg gate refuses the Proc while the claim holds, as it refuses a
dying one. Linux refuses to begin a group stop while `group_exec_task` is set,
and its exec waits killable, not stoppable.

**What does not change.** The latch's arming, and its wake for every thread
outside a stop park; every other sleep,
including a stopped thread's outer syscall wait once its stop clears; the stop,
conversion, release and resume paths; death winning at both parks, checked at the
top of every pass and again after the wake condition (§5f point 8); a caught
note's handling. There is no ABI change: no syscall, errno, ctl verb, note name or
disposition changes.

**Invariants.** No new §28 row: this tightens I-39's "execution control
stopped-only", since a stop now holds until an owner clears it or the group dies.
I-9 is untouched: group death is the wake these sleeps must not lose, and they
register for it exactly as `sleep` does; the latch's wake is deliberately not a
reason for them to return.

- **NoLostStop** and **NoEL0AfterStopped** now hold against a latched interrupt:
  a confirmed-stopped thread that is sent one stays parked.
- **ParkEndsOnlyInDeath** (new, an action property): a thread leaves a park for
  `dead` only once group death is published.
- **SpawnReturnsAfterBirth** (new, in Safety): a held spawn returns only once its
  child is released or dead; a latch on the spawner does not end the wait.
- **LatchedHeldChildEnds** is retired. A held child with an interrupt latched
  stays held until it is released, converted and resumed, or killed, and that is
  the rule.

**The spec.** In `debug_stop.tla` an interrupt may be latched on any target
(`PostInterrupt`, no longer HELD-only), and its wake (`"intr"`) reaches a Thread
in either park, which stays parked while its stop or hold stands. One may also be
latched on the held spawn's spawner inside its birth wait (`PostSpawnerInterrupt`,
the ghost `slatch`), and the wait goes on. A licensed Thread meets the note at a
checkpoint outside the model. The vfork suspend is outside it too (`cow.tla`
models its release, not interrupts); the kernel test of the suspend the two share
is its witness. Three new buggy cfgs:

- `tail_latch_erets`: the tail's park leaves on the latch and erets, as before
  §5g (NoLostStop: a confirmed-stopped Thread runs).
- `latch_ends_stop`: a park ends its Thread on the latch, as the birth park did
  before §5g (ParkEndsOnlyInDeath).
- `spawner_latch_returns`: the birth wait returns on the spawner's latch, as
  `await_child_release` did before §5g (SpawnReturnsAfterBirth).

`birth_latch_erets` stays. `birth_latch_rerun` and its property are retired: no
design keeps a latch exit whose re-run could spin.

The kernel's walks pass a stop park by, where the model's `"intr"` wake reaches a
park and is absorbed. The absorb changes no variable, so the kernel's runs are
among the model's, with steps left out. ParkEndsOnlyInDeath and
SpawnReturnsAfterBirth restate the clean model's own guards (a park's only exits
are the resumes and death; the spawner returns only on its release), so the
clean run cannot fail them. Each earns its place by the buggy cfg that puts a
pre-§5g exit back and violates it; it is the kernel tests that hold the code to
the rule. The exit close is outside both models, which have no closer; its
witnesses are the kernel tests.

**Tests.** Kernel tests drive real threads in a synthetic Proc: `sleep_death_only`
does not return for a latch armed before it slept or while it slept, and returns
`SLEEP_INTR` for group death; a thread stopped inside an ordinary sleep stays
parked when an interrupt is latched, and unwinds for it only once the stop
clears; the latch's walk and a second stop's walk pass over a thread in its stop
park, which is never switched in, while a control thread of the same Proc
outside a park is reached; a held spawn's birth wait does not return while its
child is unborn and its own latch is armed; a held child keeps its hold through
an interrupt, its parked thread never switched in, and dies of the note once
released, and a converted one with a zeroed SP stays parked through a stop and
an interrupt until it is killed; a dying Proc's closer never parks for a stop,
and one parked while its group lived leaves the park when the group dies; the
scans that `stop`, `waitstop` and a step's wait poll read a dying target as
gone, where `/proc/<pid>/wait` waits on; a dying Proc takes neither stop, its
parent gets no stop report, and `/ctl/procs` does not show it as STOPPED,
beside a live Proc that takes both; a parent's wait reports neither latch of a
dying child, beside the same child alive, which reports its continue; the 9P
client's reader handoff passes over an op parked for a stop, which a dying
Proc's thread never is, since a dying Proc takes no stop; and the orphan rule
hups the running member of a group whose stopped member lives, but not that of a
group whose only stopped member is dying. A device witness in `/debug-probe`
stops a compute-bound child and posts it an `interrupt`: the child stays stopped
and alive, and after `start` it dies of the interrupt. A second, `/jc-probe`'s
`killst` rung after the root pivot, job-stops a child that holds a staged write
on the 9P root and kills it: the child is reaped with no resume, and its write
reaches the file. Each test is run red first, on a kernel without the rule it
pins.

**Scope.** `kernel/sched.c` (the death-only mode of the shared sleep core),
`kernel/notes.c` (the group-death leg of `thread_die_pending`, on its own),
`kernel/proc.c` (the five waits, the three walks' skip, the tail's reader, both
stop delivers' dying check, the orphan rule's stopped test and the wait's report
arm), `kernel/include/thylacine/proc.h` (the park predicate), `kernel/devproc.c`
(the stop scan's and the step scan's dying target), `kernel/devctl.c` (the
STOPPED column), and the spec
with its cfgs. Nothing in userspace
changes but the witnesses (`/debug-probe`, `/jc-probe` and their child
`/debug-child`).

## 5h. Per-thread files — `/proc/<pid>/thread/<tid>/` (thread-model C7)

Operator-voted 2026-10-21 (thread-model decision 6: "yes, with the debugger's
focus kept for breakpoints"). Designed 2026-10-28.

**The gap.** The Proc-level debug files report one thread: the focus, the thread
whose breakpoint, step or watchpoint stopped the Proc, else main (§5c.7). A
debugger of a multi-thread target -- a Go program's Ms, a pthreads program --
wants every thread's registers at a stop: Delve lists the threads and reads each
one's frame to place every goroutine. Through the Proc-level files it can read
only the focus or main, so a goroutine parked on any other M has no frame to
show. The focus stays as it is, because it is what makes a breakpoint report
coherent (§5c.7); the per-thread layer sits beside it and names a thread
explicitly.

**The layout.**

| Path | Kind | Contents |
|---|---|---|
| `/proc/<pid>/thread/` | directory (`0555`) | one directory per live thread of the Proc, named by its decimal tid |
| `/proc/<pid>/thread/<tid>/` | directory (`0555`) | `regs`, `fpregs`, `kregs`, `kstack` |
| `.../<tid>/regs`, `fpregs` | `0600` | the named thread's saved EL0 frame and FP/SIMD state, in the Proc-level formats (§4.1) |
| `.../<tid>/kregs` | `0400` | the named thread's kernel-side frame and `tpidr_el0` (§4.1) |
| `.../<tid>/kstack` | `0400` | the named thread's symbolized kernel stack (§5b) |

Each file has the format, the mode and the gates of the Proc-level file of the
same name; only the thread differs. `regs` and `fpregs` read and write, and both
directions need the Proc fully stopped; `kregs` reads under the same stop; all
three pass the I-39 gate, and their reads the dump seal (§3.2). `kstack` reads a
settled thread with no stop (§5b) and prints `#0  <running>` for one on a CPU.
The kernel half of `kregs` and the raw addresses of `kstack` go only to the
`CAP_DEBUG`/`CAP_HOSTOWNER` tier (I-16), as at the Proc level. A thread that is
exiting, or no longer the Proc's, has no files: the walk to it fails, and an
open file whose thread has gone reads as not found, the result a reaped Proc's
files give.

Three things stay per Proc. `mem` is one address space shared by every thread.
`ctl` and `wait` run and watch the Proc as a whole: a stop parks every thread,
and `start` resumes every thread (the all-stop model; Delve's own on Linux).
`status` and `sched` already describe the Proc, and `sched` lists every thread's
scheduler row.

**Stepping one thread: `step <tid>` on the Proc's `ctl`.** `step` with no operand
steps the focus, else main, as before; `step <tid>` steps the named thread, under
the same conditions (the writer holds the debug slot, the Proc is fully stopped)
and with the same result: the thread runs one instruction, its EC 0x32 re-stops
the Proc through `proc_debug_fault_stop`, and the stepped thread becomes the
focus, so the Proc-level files then report it. As with the operand-less step,
the resume is the Proc's: every parked thread runs until that re-stop, and only
the named thread is single-stepped. Its step-over of a breakpoint at its PC is
its own (the breakpoint is loaded disabled for that thread alone), so no other
thread passes the breakpoint unseen. A tid that names no live thread of the
Proc refuses the write. The thread-model review (THREAD-MODEL-REVIEW-FABLE
6.4) listed a per-thread `ctl`; this design has none. The debug slot is owned by
the open Proc-level `ctl` file (§7.2: `debug_owner` is that Spoor, released when it
closes), and every run-control verb checks that its writer is that file. A
per-thread `ctl` is a different open file and could not show that it belongs to
the slot's owner. Giving it a slot of its own would admit a second debugger;
tying it to the first would need a second ownership mechanism beside the one
§7.2 audited. Linux names the thread the same way: `PTRACE_SINGLESTEP` takes a
tid, on the tracer's single attachment to the process. There the other threads
stay stopped while one steps; here the step resumes the Proc, as GDB's default
stepping does.

**Qids.** The Proc-level encoding is unchanged, `(pid << 32) | kind`, with one new
kind for the `thread` directory. A per-thread object's path is
`(tid << 32) | PQS_TID_FLAG | kind`, where the kind is the tid directory's or one
of the four files', and its `qid.vers` is the pid -- Plan 9's devproc keeps the
pid in the version the same way (`PID(q) = q.vers`). The flag keeps the two path
spaces apart: Procs and threads draw from one id space and a main thread's tid
is its pid (ARCHITECTURE 7.3.4), so without it `/proc/5/regs` (the focus) and
`/proc/5/thread/5/regs` (thread 5) would share a path. The pid cannot share the
path with the tid: both run to 31 bits and the kind needs room of its own.

Every use resolves afresh: the pid to its Proc under `g_proc_table_lock`, then the
tid in that Proc's thread list under its `threads_lock` (ARCHITECTURE 7.3.1; every
lookup of a thread by tid walks the list under that lock). Nothing holds a
thread pointer between operations, so a thread that exits between the walk and
the read, or a Proc reaped while a file stays open, leaves a name that resolves
to nothing. An exec gives the execer the pid as its tid and retires its old tid
(7.3.4); a file opened through the old tid then resolves to nothing, and the
thread is found again under the pid.

**Who sees the threads.** Listing `/proc/<pid>/thread/` and walking to a tid are
both gated: the caller must be the target's owner or hold `CAP_HOSTOWNER` (OQ-4,
the gate on `sched`, which already discloses every tid), or be debug-authorized
for it (I-39, so a `CAP_DEBUG` debugger reaches the files it is entitled to
read). The walk is gated as well as the listing, because the set of tids is the
information the gate protects, and a walk that answered for any tid would
disclose it one probe at a time. Walking to `thread` itself is ungated, as every
Proc-level name is. The files keep their own gates; passing the walk gate grants
nothing beyond the names.

**Listing `/proc`.** The per-thread layer is a directory tree an operator browses,
so devproc gains `readdir` for its four directory kinds (seam-932's devproc half;
`ls /proc` failed with `EOPNOTSUPP` until now). The root lists the pids, the pid
directory its files and `thread`, the thread directory the live tids, and a tid
directory its four files. A caller running as none sees only its own pid at the
root, the `/ctl/procs` rule (`devproc_none_walled`); the thread directory lists
under the gate above. Each entry's cookie is the resume point, as the readdir
contract requires (strictly increasing, never 0): the id plus one for pids and
tids, the entry's position plus one in a fixed directory. The id listings are
generated in increasing id order from the cookie on each call, with no snapshot
held between calls: a call takes the next run of ids above the cookie in one
pass under the lock, so a Proc or thread created during a listing appears if
its id lies beyond the cookie, and one that ends is not listed again. Ids are
never reused, apart from the exec's pid move, which keeps the pid in use, so an
id once listed is never listed again under a different object.

**Invariants.** No new §28 invariant. I-39 holds: the per-thread files expose
exactly what the Proc-level files expose about the focus, for a thread the
caller names, behind the same gates and stop rules, and `step <tid>` is the
existing step with a chosen target. The walk gate is OQ-4's, extended by I-39.
`debug_stop.tla` and `debug_step.tla` do not model which thread a file reports,
so neither changes.

**Tests.** Kernel tests: the thread directory of a multi-thread Proc lists each
live tid once, in increasing order, across buffers too small for the whole
listing; a reader neither owning the Proc nor holding `CAP_HOSTOWNER` or debug
authority can neither list it nor walk to a tid, while its owner and a
`CAP_DEBUG` holder can; with the Proc stopped, each thread's `regs` reads that
thread's frame, including when the newest thread has exited (the thread-model
review's C7 gate), and a write lands in the named thread's frame only; `step
<tid>` arms the named thread and no other and refuses a tid that is not the
Proc's; once a thread has gone, its open `regs` and `kstack` refuse a read and
its open directory a listing, with the bare -1 a program sees as `I/O error`
(the manual's wording); a thread's object refuses a control
verb, even one forged from the qids the walk does make; the root, pid and tid
directories list completely and resume from their cookies. Each is run red
first. The kernel fixture parks no thread a resume can wake, so the step's fire
and the focus it sets are witnessed elsewhere: by `specs/debug_step.tla`, and in
the guest by the debug-probe `threads` leg, which steps one thread of a
multi-thread target whose newest thread has exited and reads the Proc-level
`regs` as that thread.

**Scope.** `kernel/devproc.c` (the walk, the qid encoding, the per-thread
readers and the step operand, `readdir`, the stat modes) and the manual's
processes section. The Ambush port reads the Proc-level files today; teaching it
the per-thread layer is the debugger's change, and follows this one.

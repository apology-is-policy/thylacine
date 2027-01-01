# Tickless idle (NO_HZ_IDLE) -- design

Status: DESIGN (scripture-first; no code). Surfaced by the #299 HVF idle-spin
re-investigation (`memory/bug_299_hvf_idle_tickless.md`). User voted "tickless
idle" (2026-06-21) as the durable fix over the 250 Hz stopgap. This document is
the design pass; on signoff it lands as a scripture commit (this doc + an ARCH
section 8 subsection + the audit-trigger row + the CLAUDE.md row), THEN the impl
arc TI-1..TI-3, THEN the focused audit.

---

## 1. Problem (measured, ground-truthed)

Thylacine runs a **1 kHz periodic timer tick on every CPU and never stops it**,
even when a CPU is idle (`kernel/main.c:352` `timer_init(1000)`; the IRQ handler
`arch/arm64/timer.c:150` unconditionally re-arms `g_reload = freq/hz` every
fire). The tick exists to preempt a *running* thread (slice accounting) and to
expire deadlined sleepers (`timerwait_tick`). An **idle** CPU has no running
thread to preempt, yet it still takes 1000 timer IRQs/s.

Under HVF on Apple Silicon this is expensive: each tick costs a VTIMER exit + two
emulated-GICv2 `GICC_IAR`/`GICC_EOIR` MMIO vmexits + a WFI re-entry that, at a
1 ms period ~= HVF's ~1 ms wake latency, **never parks before the next tick
fires** (the storm regime).

Measured (all ground-truthed to a healthy `login:` end-state; console on a file
backend so the interactive chardev is out of the picture):

| Config | Tick | Idle CPU% |
|---|---|---|
| HVF | 1000 Hz | **332%** |
| HVF | 250 Hz | **5.2%** |
| TCG | 1000 Hz | 21.5% |

The 4x-tick-cut -> 64x-idle-drop confirms the storm/wake-latency amplifier: once
the tick period clears the host wake latency, the host genuinely parks. This
corrects `memory/bug_110...`'s "interactive chardev kick / nothing to do"
closure -- the spin is a general HVF tax of the never-stopped tick, sample-proven
(idle QEMU main thread parked in `mach_msg`; vCPU threads churning
`hvf_vcpu_exec`/`hv_vcpu_run`/`hvf_wfi` with GIC-MMIO data-aborts).

This is primarily a **dev-loop / power cost** (the HVF fast loop burns host CPU
and battery; a real ARM64 board with an in-silicon GIC pays far less per tick but
still wakes a deep-idle core 1000x/s pointlessly). It is not a guest-correctness
bug. But a never-stopped idle tick is a real defect of the design, and the fix is
what every production OS does.

---

## 2. Prior art (heritage + SOTA + fit)

- **Heritage (Plan 9):** Plan 9 runs a periodic `HZ` clock tick per processor,
  same as us. It does not do tickless idle -- so the heritage gives us the
  periodic-tick baseline, not the fix.
- **Modern SOTA (capability microkernels):** seL4 and Zircon are **tickless by
  design** -- there is no periodic tick at all; the timer is programmed to the
  *next deadline* (one-shot), and preemption is driven by per-event timers. This
  is the end state. Linux/FreeBSD, coming from a periodic-tick heritage like ours,
  converged on the intermediate **NO_HZ_IDLE / dynticks-idle**: keep the periodic
  tick while a CPU runs a thread, stop it when the CPU goes idle, arm a one-shot
  to the next deadline, resume periodic on wake. (The FreeBSD-on-M1 datapoint:
  `kern.hz` 1000->100 took idle 300%->5% -- the same lever we measured.)
- **Fit for Thylacine:** Thylacine's preemption model *relies* on the periodic
  tick for a running thread's slice accounting (`sched_tick` decrements
  `slice_remaining`; the I-17 latency budget + the RW-11 #60 6 ms-slice-cliff
  analysis are all framed around the 1 kHz tick). Removing the periodic tick
  globally (full tickless / NO_HZ_FULL) would rework that whole model and is
  unnecessary for the idle problem. **NO_HZ_IDLE is the exact-fit increment:** it
  keeps the 1 kHz periodic tick for any running thread (so I-17, the slice model,
  and the tick-coupled kernel tests are all byte-unchanged) and stops the tick
  ONLY on a genuinely-idle CPU (the actual cost). The seL4-style full
  deadline-driven scheduler is the v2.x end state, out of scope here.

Decision: **NO_HZ_IDLE**, not NO_HZ_FULL.

---

## 3. Mechanism

When a CPU selects its **idle thread** (run tree empty, nothing runnable), it
stops taking the periodic tick and instead arms a **one-shot** timer to the
nearest pending wake; on any wake it resumes the normal periodic tick.

### 3.1 The one-shot deadline

The wake an idle CPU must still honor is a deadlined sleeper
(`tsleep`/`torpor`): a thread on this CPU's timer base whose
`sleep_deadline` (a `CNTVCT` counter value) will pass. The idle CPU arms:

```
target_cnt = min( earliest deadline on this CPU's base (if any),
                  now + TICKLESS_IDLE_BACKSTOP )
arm one-shot at target_cnt   (CNTV_TVAL = target_cnt - now, clamped)
```

- `earliest deadline`: `timerwait_earliest_deadline()`, one load of the base's
  `earliest`, the head's deadline, kept under the base's lock. Returns 0 if none.
- `TICKLESS_IDLE_BACKSTOP`: a long bounded cap (proposed **100 ms**; tunable) so
  an idle CPU wakes at most ~10x/s even with no pending deadline. This is the
  defense-in-depth answer to the documented dropped-IPI hazard (smp.c:145: a
  dropped `IPI_RESCHED` was historically masked by the always-armed timer).
  #868 made the cpu0 `IPI_RESCHED` path reliable, so the work-arrival wake is
  authoritative; the backstop exists only so that IF an IPI is ever dropped, an
  idle CPU self-heals within the backstop instead of hanging. 100 ms keeps idle
  cost negligible (~10 wakes/s/CPU vs 1000) while bounding a hypothetical
  dropped-IPI latency to a hiccup, not a hang.

A genuinely-idle CPU with no deadline therefore wakes ~10x/s instead of 1000x/s
-- below the HVF wake-latency threshold, so the host parks. Expected HVF idle:
~0% (better than the 250 Hz datapoint's 5.2%, because idle has effectively no
ticks rather than a 4 ms tick).

### 3.2 Work-arrival wake (already exists, tick-independent)

A CPU becomes runnable-again via `sched_notify_idle_peer()` (`kernel/sched.c:569`):
a peer that `ready()`s work finds an `idle_in_wfi==true` CPU and sends it
`IPI_RESCHED` (`gic_send_ipi`). This path is **independent of the periodic
tick** -- it already works today and is what wakes an idle CPU for new work. The
one-shot is only for *timed* wakes (deadlines); work-arrival rides the IPI.

### 3.3 Resume periodic on wake-to-running (the as-built restore, TI-2)

When an idle CPU wakes (one-shot fires, `IPI_RESCHED`, or any device IRQ), the
idle loop -- still inside its IRQ-masked region, before any placed work is
dispatched -- does two things:

```
timer_arm_this_cpu()    // restore the 1 kHz periodic tick
timerwait_tick(..)      // service any passed deadline explicitly, another CPU's too (9.12)
```

Both are load-bearing, and the TI-2 impl surfaced *why* the naive "just let the
one-shot's handler re-arm periodic" sketch is insufficient:

- **`timer_arm_this_cpu()` covers the IPI-wake I-17 window.** A CPU woken from
  tickless idle by an `IPI_RESCHED` (work placed) has its one-shot *still armed*
  to the far target -- no timer fired. Without an explicit re-arm, the placed
  thread would run up to the backstop (100 ms) with no slice tick, starving a
  co-runnable peer (an I-17 violation). Re-arming periodic here means the placed
  work runs with 1 kHz ticking immediately.
- **`timerwait_tick()` covers the deassert-vs-deadline hazard.** Re-arming
  periodic writes `CNTV_TVAL = g_reload > 0`, which *deasserts* the one-shot's
  pending timer IRQ (the generic timer is level-sensitive: `ISTATUS` drops when
  `TVAL > 0`). So the timer IRQ handler will NOT run for that fire -- and the
  handler is where `timerwait_tick` normally wakes the deadlined sleeper. Left
  there, the sleeper would never wake (a busy-spin: the idle loop re-reads the
  still-past deadline, arms a MIN one-shot, fires, deasserts, repeats). Running
  `timerwait_tick` explicitly here wakes the sleeper now; on an IPI-wake (no
  deadline passed) it is a cheap no-op scan.

The next `sched()` then dispatches the woken sleeper / placed work with periodic
ticking, or re-enters the idle park (re-arming the one-shot) if the wake found
nothing runnable (a redundant one-shot, or a deadline already serviced by
another CPU). The whole restore runs under the same `spin_lock_irqsave(NULL)`
region as the arm + WFI, so it completes before the pending IRQ is taken at the
unmask -- a placed thread never runs un-ticked.

### 3.4 Per-CPU: each CPU covers its own timer base

Each CPU independently goes tickless when *its* idle thread is selected, and
covers its own timer base only (ARCHITECTURE.md 8.8). A sleeper links on the CPU
it runs on, which then goes on to idle with that deadline in its base, so no
other CPU arms its timer for it. One that is awake wakes the sleeper all the same
when that CPU is over 2 ms late for it (`serve_late_peers`, 9.12). The exception is a secondary with no armed tick, which
links on cpu0's base and kicks cpu0, whose next park reads the new head.

---

## 4. Invariant (I-9 generalization) + the arm-race

**I-9 (no wakeup lost between cond-check and sleep) generalizes to the idle
one-shot arm:** an idle CPU must not miss (a) a work-arrival or (b) a deadline
between the moment it computes "nothing runnable / nearest deadline = D" and the
moment it is parked in WFI.

The idle loop already holds the structure that makes this safe
(`bootcpu_idle_main`, sched.c:439; the secondary equivalent in
`per_cpu_main`): the whole `set idle_in_wfi=true -> sched() -> WFI` sequence runs
under `spin_lock_irqsave(NULL)` (IRQs masked), and a masked-pending IRQ makes the
subsequent WFI return immediately. The tickless arm slots in as:

```
spin_lock_irqsave(NULL)
sched_set_idle_in_wfi(true)        // register: peers will now IPI us on work
sched()                            // observe: nothing runnable -> idle selected
// --- tickless arm (new) ---
D = timerwait_earliest_deadline()              // one load, no lock
arm one-shot at tickless_target_cnt(now, D, BACKSTOP)   // min(D, now+BACKSTOP)
// --------------------------
wfi
sched_set_idle_in_wfi(false)
// --- wake-to-running restore (new; section 3.3) ---
timer_arm_this_cpu()               // periodic, before any placed work runs (I-17)
timerwait_tick(..)                 // service the deadline (the deassert covers it), and before
                                   // it what another CPU has long let pass (9.12)
// --------------------------------------------------
spin_unlock_irqrestore(NULL, s)
```

As-built, this whole body is the shared `sched_idle_park(bool tickless)` in
`kernel/sched.c`, called by `bootcpu_idle_main` (always `tickless=true`) and
`per_cpu_main` (`tickless=timer_armed` -- false until a secondary's timer PPI is
enabled, then the byte-identical pre-preempt WFI-on-IPI behavior). The pure
arm-decision `tickless_target_cnt(now, deadline, backstop)` is unit-tested.

Register-then-observe (the existing R7 F128 ordering) is preserved: `idle_in_wfi`
is set BEFORE the arm + WFI, so a peer that `ready()`s work after the arm sends an
`IPI_RESCHED` that the WFI sees pending and exits on -- the work-arrival wake is
never lost. A deadline added in the arm window is either (i) already <= the armed
target (the one-shot catches it), or (ii) a new *nearer* deadline added by some
CPU which, on its own idle-enter, arms to the new nearest -- and if that adder is
a running CPU it is still periodically ticking and `timerwait_tick` catches it
within a tick. No deadline is lost.

**Lock order:** the arm reads the base's `earliest` with no lock, so it adds no
edge at all. A stale read costs one early wake or, for a link from another CPU,
the wait until that link's kick lands: `gic_send_ipi` orders the store before the
IPI. The test phase gates the kick off, and the backstop then bounds it.

**Timekeeping is unaffected.** `CLOCK_MONOTONIC`/`REALTIME` read `CNTVCT_EL0`
(the always-running counter), NOT the tick (`timer_now_ns`, timer.c:185). The
`g_ticks` counter (cpu0-only, a busy-wait + diagnostic timebase) freezes while
cpu0 is idle -- but `timer_busy_wait_ticks` runs in a *running* thread context
(so cpu0 is not in the idle loop and still ticks), and nothing reads `g_ticks` as
a wall clock. The slice accounting (`sched_tick` decrement) only matters for a
running thread, which always has the periodic tick. So no time- or slice-coupled
behavior changes.

---

## 5. What it does NOT touch (the safety envelope)

- **I-17 / slice model / RW-11 #60:** the periodic 1 kHz tick is byte-unchanged
  for any *running* thread. Preemption granularity is unchanged. The 250 Hz
  stopgap's I-17 tradeoff does NOT apply -- tickless keeps 1 ms slices.
- **The tick-coupled kernel tests:** the 100 Hz experiment broke 4 scheduler-test
  preconditions because it slowed the tick *globally*. Tickless keeps the tick at
  full rate whenever a thread runs (the tests run threads), so the test timing is
  unchanged. (Verified expectation, re-confirmed by the SMP gate at TI-3.)
- **The wake protocol:** `sched_notify_idle_peer`/`IPI_RESCHED`/`idle_in_wfi` are
  unchanged; tickless only changes WHEN the *timer* fires, not how wakes work.

---

## 6. Surface + sub-chunk plan

Audit-trigger surface: **scheduler + timer** (both in the trigger table). The
idle/wake lineage (#788/#806/#807/#808/#860/#809/#811/#926) is the most
bug-prone in the tree, so this gets a focused Opus-4.8-max audit.

- **TI-1 (primitive, no behavior change):** `timer_arm_oneshot_cnt(target_cnt)` /
  `timer_disable_this_cpu()` in timer.c (clamped to `[TIMER_MIN_RELOAD,
  TIMER_MAX_RELOAD]`; a target already <= now arms the minimum so it fires
  immediately) + `timerwait_earliest_deadline()` in sched.c. Unit tests. The
  periodic tick still drives idle -- no observable change yet.
- **TI-2 (integration, the audit-bearing chunk):** wire the tickless arm into
  `bootcpu_idle_main` + the `per_cpu_main` secondary idle loop; the I-9 arm-race
  (section 4); resume-periodic-on-wake. Add `TICKLESS_IDLE_BACKSTOP`.
- **TI-3 (verify + close):** re-measure HVF idle (target ~0%, the #299 method);
  SMP gate (default+UBSan x smp4/smp8 -- the idle/wake path is the SMP-sensitive
  one); the focused audit (I-9 arm-race, the dropped-IPI backstop, lock order,
  timekeeping, the redundant-coverage soundness); kernel tests (a deadlined
  sleeper still wakes on time under tickless; a cross-CPU `ready()` still wakes a
  tickless-idle CPU; an idle CPU's tick count stops advancing); docs (this doc as
  the as-built reference + a `docs/reference/11-timer.md` / scheduler-reference
  update + the audit-trigger row).

---

## 7. Rigor: spec-first (RESOLVED -- user-voted 2026-06-21)

The scheduler surface had **spec-first RE-ENABLED** (the deep-smp-review,
ARCH 8.4) because the original `scheduler.tla` was structurally blind to a bug
class. Tickless idle touches the idle/wake path -- the same surface -- so the
user voted **spec-first** (consistent with the SMP-redesign + death_wake
precedents + the bug-prone idle/wake lineage #788/#860/#809/#811).

The I-9 no-lost-wake property tickless leans on is already modeled in part:
`scheduler.tla` models `EnterWFI` + `IPI_Deliver`-clears-`wfi[dst]`, and
`tsleep.tla` models the deadline wake. The tickless change adds "at idle-enter,
arm a one-shot to the nearest deadline" -- a new action over existing state.

**Plan (model-first, BEFORE TI-2 impl):** extend `specs/scheduler.tla` with an
`ArmIdleOneShot` action (an idle CPU, having registered `idle_in_wfi`, arms a
one-shot to the nearest deadline) and the invariant that no work-arrival wake nor
deadline is lost across it; plus a `scheduler_buggy.cfg` counterexample
(arm-BEFORE-register, i.e. observe-then-register => a work-arrival in the window
is lost => the idle CPU sleeps to the backstop with runnable work pending). TLC
must be green on the clean cfg + violate on the buggy cfg before TI-2 lands. The
extension reuses the existing `scheduler.tla` state (it does not invalidate the
landed cfgs); if reuse proves to entangle the audited model, fall back to a
sibling `sched_tickless.tla` (the `sched_oncpu`/`sched_alpha` precedent of a new
module rather than mutating the load-bearing one). SPEC-TO-CODE + the spec
inventory (ARCH 25.2 + CLAUDE.md) update with the spec commit.

---

## 8. Result (MEASURED at TI-3)

HVF idle: **332% -> ~0.3%** (the #299 method re-run: a direct `-serial file:`
HVF boot to login, steady-state `top`/`ps` = 0.3-0.7% process CPU, the vCPU
threads parked in `hvf_wfi` instead of churning `hvf_vcpu_exec` per-ms). A
~1000x reduction -- and below the 250 Hz stopgap's 5.2%, because a genuinely-
idle CPU now takes effectively zero ticks (the backstop is ~10 Hz) rather than a
4 ms tick. No change to running-thread behavior, the slice model, I-17, or the
kernel-test timing (the suite is 971/971 at `--cpus 4`, the secondary idle loop
tickless). The durable fix; production parity (Linux NO_HZ_IDLE / FreeBSD
dynticks).

**TI-3 close (verified green):** the SMP gate PASS -- 0 corruption across all
configs (default+UBSan x smp4/smp8, N=10 = 40 boots, 0 corruption / 0 timing);
the focused Opus-4.8-max audit 0 P0 / 0 P1 / 0 P2 / 3 P3 (CLEAN, NOT dirty: F1
stale-comment + F2 overflow-boundary-comment FIXED, F3 = this empirical proof,
the documented close gate); spec gate GREEN (`sched_tickless` clean +
`BUGGY_PARK` counterexample).

---

## 9. TI-4 -- the work-conservation regression + the push synthesis

Status: DESIGN (Direction A, user-voted 2026-06-21). TI-4a (the spec) lands
first; TI-4b..e fill in the as-built impl. Detail of the investigation:
`memory/project_ti4_research.md`.

### 9.1 The regression TI-3 missed

TI-3 was gated on CORRECTNESS (the SMP gate = 0 corruption) and IDLE COST (the
HVF re-measure = 332% -> 0.3%), but **never on multi-core THROUGHPUT.** A 2.4x
boot regression sailed through: HVF boot-to-`login:` went **7.2s -> 17.5s**
(ground-truthed, every timing boot to a healthy guest end-state).

Root cause (ground-truthed against the code): the never-stopped 1 kHz tick was
silently the **work-stealing RE-POLL.** Thylacine's v1.0 work-conservation on a
uniform topology is *pull-with-one-kick*: `ready()` enqueues a waking thread on
the WAKING CPU's own run tree, then `sched_notify_idle_peer()` kicks exactly ONE
idle peer (scan from `self+1`, no rotation) to come `try_steal`. The kick is
best-effort -- it wakes one peer, may re-target a not-yet-cleared peer, and is
suppressed entirely during the in-kernel test phase (`g_sched_notify_enabled`
off). The 1 kHz tick was the catch-all: every idle CPU re-ran `sched()` ->
`try_steal` every 1 ms, so whatever the single kick missed was pulled within
1 ms. NO_HZ_IDLE removed that re-poll; queued work then stranded on a busy CPU
until the 100 ms backstop -> the spawn+IPC-heavy boot serialized.

Two load-bearing re-poll consumers: (1) the in-kernel test phase (notify gated
off -> EVERY cross-CPU handoff relied on cpu0's idle re-poll; cpu0's
`bootcpu_idle_main` went tickless during tests because it always passed
`tickless=true`); (2) the production post-test phase (the single kick has gaps
the 1 ms tick covered).

**The process lesson (owned):** a tickless-idle change is a SCHEDULER change;
gating it on idle cost + correctness without a throughput gate was the miss. The
TI-4 fix MUST add a perf gate (section 9.5) so this cannot regress silently again.
The "load-aware backstop" experiments (a park-time "any peer busy" signal, a
50 ms activity-window) all FAILED -- a park-time signal cannot see work readied
AFTER the park, and an activity-window driven by a single ~20 Hz periodic poller
drags every idle CPU to a fast backstop (~100% idle). The fix is not a smarter
poll; it is to stop polling.

### 9.2 Prior art (SOTA convergence -- the two-mechanism minimum)

Three primary-source research passes (Linux NO_HZ_IDLE, FreeBSD ULE, seL4 +
Zircon) converge on splitting work-conservation into TWO distinct mechanisms,
and conflating them is exactly the TI-3 mistake:

- **PLACEMENT is push, never tick-driven -- everywhere.** Linux
  `try_to_wake_up` -> `ttwu_queue` -> unconditional `smp_send_reschedule` to a
  parked CPU; seL4 `possibleSwitchTo` -> enqueue-on-target + reschedule-IPI;
  Zircon `FindTargetCpu` (prioritizes idle cores) + `mp_reschedule`. The
  periodic tick was NEVER how a freshly-woken task reached an idle CPU. So
  stopping the idle tick creates no placement hole -- *if* placement pushes.
- **REBALANCE of ALREADY-QUEUED work is the leg the tick covered**, and a fixed
  idle backstop is the wrong shape for it (it is *periodic* -- the cost being
  deleted -- and *idle-side* -- the parked CPU cannot pull). The SOTA answer is
  the inverse: a BUSY CPU -- still ticking, since tickless stops only the IDLE
  tick -- detects imbalance and PUSHES (kicks) one idle peer. Linux moved nohz
  balancing pull->push specifically so idle CPUs stay fully tickless; ULE kicks
  an idle peer at enqueue when it has excess + keeps a slow (~1 s) `sched_balance`
  backstop; seL4 gives up auto-balancing entirely; Zircon keeps pull-steal but
  triggers it at reschedule context, never an idle poll.

Consensus minimal sound design: **push-complete PLACEMENT (eliminates the wakeup
poll) + push-on-overload REBALANCE (a busy CPU kicks an idle peer) + a coarse
periodic backstop as pure defense-in-depth.** No idle CPU ever polls.

### 9.3 The Thylacine mapping (Direction A)

The fix lands cleanly because most of it already exists:

- **Push-complete placement.** `select_target_cpu` is extended to PREFER an idle
  CPU when one exists (reading the existing `idle_in_wfi` flag), production-gated
  on `g_sched_notify_enabled`. The cross-CPU enqueue MECHANISM already exists --
  `ready_on(target)` + `need_resched_set(target)` + `sched_notify_cpu(target)`
  IPI -- but is gated behind `g_sched_hetero` (HMP-misfit only), inert on v1.0.
  The fix routes uniform-topology placement through it. SAFETY is already proven:
  `sched_alpha.tla` models `Place` with a NON-DETERMINISTIC target, so
  placement-on-idle is inside the proven envelope; `sched_tickless.tla` proves
  the place+IPI no-lost-wake (I-9). This fixes the boot spawn-storm at its root
  (spawns spread across idle CPUs immediately, one IPI each).
- **Push-on-overload rebalance.** A busy CPU's `sched_tick` (still running at
  1 kHz -- tickless stops only the IDLE tick) checks "my runq has surplus (>=2
  non-idle runnable) AND an idle peer exists" and kicks the peer to `try_steal`.
  Rides the tick we keep; replaces "every idle CPU re-polls every 1 ms" with "a
  busy CPU kicks one idle peer only on real surplus." Modeled by
  `sched_rebalance.tla` (section 9.4).
- **The 100 ms backstop stays** -- but becomes pure defense-in-depth (self-heal
  a dropped kick), NOT the work mechanism. So a genuinely-idle CPU still wakes
  ~10 Hz -> ~0.3% idle (the TI-3 win is preserved; it is no longer bundled with
  the regression).
- **cpu0 production-gating.** `sched_idle_park` computes `go_tickless = tickless
  && g_sched_notify_enabled`, so cpu0 stays PERIODIC during the in-kernel test
  phase (byte-identical to pre-tickless) -- closing the test-phase half of the
  regression. The secondaries already gate on `timer_armed`; cpu0 did not.

End state: **~0.3% idle AND full throughput AND proper rebalancing** -- the
complete Linux NO_HZ_IDLE model, mapped onto existing Thylacine mechanisms.

### 9.4 Spec (TI-4a; spec-first re-enabled for this surface)

`specs/sched_rebalance.tla` (a focused sibling, the `sched_oncpu`/`sched_alpha`/
`sched_tickless` precedent) models the ONE new mechanism -- the busy-side push of
already-queued work to an idle peer. Placement needs no new model (covered by
`sched_alpha.tla`). The model proves:

- `EventuallyParallelized` (surplus ~> ~surplus): queued surplus on a busy CPU,
  with an idle peer, is eventually taken off it (work-conservation). The
  property the busy-side kick restores.
- `NoLostWake` (~(parked /\ pending)): the kick respects register-then-observe
  (it lifts the kicked peer's park), so pushed work is never left asleep.

Two executable counterexamples: `buggy_nokick` (no kick -> surplus strands = the
TI-3 regression in model form, `EventuallyParallelized` VIOLATED) and
`buggy_nolift` (kick forgets the park-lift -> `NoLostWake` VIOLATED). The 100 ms
backstop is ORTHOGONAL and deliberately unmodeled, so `buggy_nokick` is a clean
stranded-work counterexample rather than a masked latency hiccup. TLC-green
model-first (clean: 117 distinct states) BEFORE the TI-4c impl. Mapping:
`specs/SPEC-TO-CODE.md`.

### 9.5 The perf gate (the missing throughput gate + the user's tool)

Built two ways, since a STEADY CPU-bound bench would NOT catch this regression
(the regression is wake/steal LATENCY under churn, not steady parallel
throughput):

- **Guest-measured boot-duration counter** (CNTVCT delta, boot-start ->
  `SYS_BOOT_COMPLETE`) wired into `tools/ci-smp-gate.sh` with a threshold (TCG
  for determinism). The cheap durable CI gate; it catches *this exact* regression
  (boot is spawn+IPC churn).
- **`/bin/cpubench`** (native libthyla-rs): single-core (ops/sec) + multi-core
  (N-worker aggregate + the scaling factor multi/single = the scheduler-health
  number) + a cross-CPU PING-PONG churn metric (thread A wakes B on another core,
  round-trips/sec = the wake/steal latency the regression hit). User tool +
  regression sentinel.

### 9.6 Sub-chunk plan

- **TI-4a:** `sched_rebalance.tla` + cfgs (this section's spec), TLC-green
  model-first. The spec commit (no kernel code).
- **TI-4b:** push-complete placement (`select_target_cpu` idle-preference) +
  cpu0 production-gating + the boot-duration counter. Measure the boot recovery
  in-guest.
- **TI-4c:** push-on-overload rebalance kick from `sched_tick`, validated against
  `sched_rebalance.tla`. The 100 ms backstop becomes defense-in-depth.
- **TI-4d:** the perf gate (boot-duration threshold in `ci-smp-gate`) +
  `/bin/cpubench`.
- **TI-4e:** focused Opus-4.8-max audit (the #788/#860/#809/#811/#926 idle/wake
  lineage) + SMP gate + HVF re-measure (confirm ~0.3% idle AND ~7.2s boot both
  return) + docs + close.

### 9.7 TI-4d AS-BUILT (the kernel work-conservation counter + `/bin/cpubench`)

Two instruments landed; together they RESOLVE the rebalance-vs-sequential fork
Direction A left open (and overturn Direction A's premise).

**The kernel work-conservation counter** (`kernel/sched.c`, exposed at
`/ctl/sched` + the `boot-wc:` banner line). A core that parks in WFI while a
runqueue holds queued-but-not-running work is the classic "wasted core" (the
work-conservation invariant -- "A Decade of Wasted Cores", EuroSys'16).
`sched_idle_park` samples `sched_has_runnable_work()` (a bounded, lock-free read
of each band's HEAD pointer only -- never a `runnable_next` walk, so it is safe
on the 3M-park hot path) at the instant it commits to parking; if work is queued,
the WHOLE park duration is charged as STARVED. Accumulators are split into a
TOTAL and a TICKLESS-only subset (`go_tickless == true`, i.e. production): a
starved PERIODIC park ends at the next <=1ms tick (the correct pre-tickless
baseline), so the TICKLESS `starved_ns`/`max` is the regression's clean signal in
isolation from the test-phase periodic re-poll. Diagnostic only -- consulted by
NO scheduling decision; relaxed stat atomics; two `timer_now_ns()` reads (a
CNTVCT register read, no vmexit) bracket the WFI.

**`/bin/cpubench`** (`usr/cpubench`, native libthyla-rs). Five modes mapping the
real load characters, each bracketing the `/ctl/sched` `wc-tickless` delta (`echo`, a byte to
another thread and back over a futex and over two pipes, came with 9.12):
`single` (1-thread ops/sec baseline), `scale` (N long-running CPU threads ->
will-it-scale efficiency T1/Tn), `yield` (long-running threads that periodically
sleep -> stresses the idle/wake path), `storm` (thread spawn/join churn ->
threads/sec), `pingpong` (2-thread cross-CPU futex round-trip -> p50/p99/p99.9/max
us, the schbench + `perf bench sched pipe` shape). Methodology: TAIL percentiles
(p99/p99.9), NEVER the mean -- a "some wakes slow" bug is a tail event the mean
hides. A boot probe (joey, gated on a CLEAN run, not a perf threshold) prints the
numbers every boot; `cpubench <mode> [N] [iters]` runs one mode bigger from the
shell.

**THE FINDING (TCG, -smp 4, the clean production-phase measurement):**
- `scale` efficiency ~= 0.9-1.0x of ideal (near-perfect 4-core parallel scaling)
  -> **throughput is NOT regressed; the scheduler is work-conserving for steady
  parallel load.**
- `pingpong` p50 ~22us / p99 ~70us / p99.9 ~110us / max ~160us -> **cross-CPU
  wakeup latency is BOUNDED and prompt; the wakee does NOT hit the 100ms
  backstop.** The TI-4b push-placement delivers the wake.
- The kernel `wc-tickless` delta during pingpong shows starved parks with a
  `max_starved` ~= 103ms (a full-backstop park) -- BUT this does NOT inflate the
  workload's actual latency (p99.9 = 110us, three orders below 103ms). The
  `starved` counter is the OVER-BROAD strict-work-conservation signal: it counts
  an idle CPU as starved whenever work is queued ANYWHERE, even when that work's
  home CPU handles it promptly.
  **CORRECTION (#363, the #33-audit F1, 2026-07-05): the disposition above was
  wrong for the multi-ms records.** The home CPU frequently did NOT handle the
  queued work promptly -- it was the PARKED CPU itself: sched() picks before it
  requeues, so a slice-expiry preempt of a solo thread dispatched the pinned
  idle, which resumed inside sched_idle_park past its own sched() and parked
  over the just-requeued thread with no re-check (no IPI exists for a local
  self-requeue). The full-backstop starved records were that self-inflicted
  park, not (only) peer backlog. Fixed by the #363 park-guard: sched_idle_park
  loops `while (cpu_has_queued_work(cs)) sched();` before committing to
  the arm+WFI. See docs/reference/15-scheduler.md "The #363 park-guard".

**Conclusion: the boot regression is PER-PARK OVERHEAD, not a work-conservation /
rebalance gap.** The workload's wakees already get prompt wakes (push-placement
works) and parallel throughput scales -- so TI-4c (push-on-overload rebalance)
would only reclaim idle cores for marginal energy/throughput, not fix latency
(which is already fine). The leading fix for the boot slowdown is
**tickless-only-on-deep-idle** (skip the arm+restore dance on the ~2.9M brief
IPI-woken parks; the tickless one-shot pays ~2-3 HVF VTIMER vmexits per park vs
the periodic ~1) -- now directly measurable with these two instruments. TI-4c is
deferred to a data-driven decision; TI-4e carries the fix + the audit + the HVF
re-measure.

### 9.8 TI-4e AS-BUILT (the kick + the 4 ms backstop + the HVF deep-park-latency finding)

**This supersedes the TI-4d-era "tickless-only-on-deep-idle" leading-fix note above** (that per-park-overhead theory was DISPROVEN: a NO_HZ state machine cut timer writes ~70x yet HVF boot got WORSE -- a write-reduction cannot fix a latency regression). TI-4e did a clean redesign (user-directed: "the fast boot falls out of the correct design, cpubench as the compass, not a smorgasbord of tricks"), root-caused the regression to ground, and landed the work-conservation push side. As-built (`docs/reference/15-scheduler.md` "Work-conservation under tickless idle (TI-4)" is the deep reference):

- **The busy-tick overload kick (TI-4c, BUILT).** `kernel/sched.c::sched_tick`, at the tail of a running CPU's 1 kHz tick: `if (g_sched_notify_enabled && t != cs->idle && cpu_has_surplus_for_kick(cs, NULL)) sched_notify_idle_peer();`. `cpu_has_surplus_for_kick` is `try_steal`'s own predicate (since 2026-12-14, operator vote M82): a lock-free relaxed read of the INTERACTIVE+NORMAL run-tree heads (the running current is unlinked), then, when one is queued, a walk past `cpu_pinned` threads under `spin_trylock` of the run-tree lock (a held lock: no kick this tick). A pinned head alone is not surplus: no peer could take it. The head read alone, `cpu_has_queued_work`, stays the #363 park-guard's and `sched_yield_hint`'s predicate, where a pinned thread must count. The kick reuses `sched_notify_idle_peer` (find a registered-idle peer, IPI_RESCHED, stop-on-first-send); the migration is pull-realized (the kicked peer's `try_steal`). Modeled by `specs/sched_rebalance.tla::Overload` (clean + `buggy_nokick` [the TI-3 regression] + `buggy_nolift` [the lost-wake], TLC-green; re-ran GREEN). This is the Linux `NO_HZ_IDLE` shape: idle CPUs deep-park, a still-ticking busy CPU drives rebalancing.
- **The affinity-ready seam.** `thread_may_run_on(t, cpu)` (always-true today) is the single future plug point for a `SYS_SCHED_SETATTR` per-thread affinity mask, consulted at `select_target_cpu` (placement) + `try_steal` (steal). User-directed "build it pluggable"; inert today, so affinity is not foreclosed.
- **The 4 ms re-poll backstop (TI-4e, user-voted).** `TICKLESS_IDLE_BACKSTOP_NS` 100 ms -> 4 ms. (It is the shortest since 9.10, not the only one.)

**THE ROOT CAUSE (the reason there is no further guest fix).** The boot "regression" is **HVF deep-park vCPU resume latency, NOT a guest bug.** Wake-source telemetry (`sched_wc_stats.tickless_{ipi,oneshot}_wakes`, in the `boot-wc:` banner) measured **99.85% of tickless parks woken by an IPI** (not the backstop) -- the wake path is push-complete. But resuming a DEEP-parked vCPU via SGI costs **~0.85 ms under HVF vs ~7 us hot** -- an emulation artifact (HVF GICv2-MMIO vmexits + the host vCPU-thread resume; #299/#890), not a scheduler defect. On bare metal an SGI to a WFI'd core is hardware-fast (~ns), so the tickless+kick design gives fast boot + ~0% idle THERE = the ideal. The 4 ms re-poll keeps the dev-loop vCPUs warm -> ~0.09 ms IPI resumes -> **HVF boot ~7 s (= tickful gold) vs ~17-35 s at 100 ms**, at ~5% HVF idle (vs 0.3%). The kick earns its place as the fast (~1 ms) parallel-surplus catch (cpubench starvation -34..-60% across parallel modes); the SEQUENTIAL boot is dominated by the per-wake latency the re-poll mitigates. v1.x: an adaptive (warm-while-active / deep-when-idle) or accel-gated backstop reclaims 0.3% HVF idle without the dev-boot cost. **Bare-metal confirmation owed at Lazarus/RPi.**

**Validation:** spec gate GREEN; in-kernel suite 972/972 (incl. `scheduler.cpu_surplus_for_kick`); HVF boot-ms A/B (tickless+kick @ 4 ms = 7.2-8.6 s vs the tickful `--no-tickless` gold 7.1 s; the 100 ms deep-park was 16-35 s); focused Opus-4.8-max audit + concurrent self-audit CLEAN **0 P0 / 0 P1 / 0 P2 / 2 P3** (both pre-existing test-fragility; `memory/audit_ti4_closed_list.md`); SMP gate. NO new §28 invariant (composes I-8 + I-9). The `cpubench` (13-mode) + the `THYLACINE_NO_TICKLESS` build flag (the tickful gold-standard lever) are the durable compass.

### 9.9 The newidle pull (2026-11-20)

TI-4's two mechanisms -- push placement onto an idle CPU and the busy side's
kick -- left one path with no steal at all. A CPU whose real thread BLOCKS
reaches its idle through `pick_next`: the pinned in-tree idle sits in
`BAND_IDLE`, so `pick_next` returns it and `sched()` never calls
`balance_pull`. When the idle's last switch-out was inside `sched_idle_park`
(one of the park's own `sched()` calls dispatched that thread, for example a
sleeper the post-WFI `timerwait_tick()` woke locally), it resumes there, past
that `sched()`, and parks with `starved` set over a peer's queue. (A thread the
IPI's IRQ-return preemption dispatched instead leaves the idle outside the
park, and the next park's top `sched()` steals.) Only its one-shot,
a busy peer's tick kick or a placement onto it ended that park. Measured on
HVF (q-ps5, work/nov03-mm1/ps5): 4 of 43 slow wakes were a thread placed on an
idle CPU that sat stalled by the host for 5.5-6.2 ms while another CPU went idle
7-820 us after the wake and parked over it until its backstop.

The fix is the third mechanism Linux has, newidle balance (`pick_next_task_fair`
pulls before it picks idle). Plan 9's single run queue never needed it. In the
park's #363 loop, once the CPU's own tree is empty and a peer has queued work, one more
`sched()` runs with the idle current, finds nothing local and steals. An
unchanged per-CPU switch count (`nctxt`) means nothing was taken (pinned work,
a contended peer lock), and the CPU parks as before; the kick still covers the
contended case. It is gated on `g_sched_notify_enabled` with the other two, so
a test-phase park behaves as before. The pull sits ahead of the tickless arm,
so a `THYLACINE_NO_TICKLESS` build pulls too: the tickful gold baseline now
includes it, and the recorded gold numbers (9.8 and the TI-4 validation's
7.1 s) predate it, so a tickless-vs-gold comparison re-measures the gold first. Spec: `sched_rebalance.tla`'s `Pull` (an optional, unfair action:
it only clears a busy peer's surplus and makes an unparked idle CPU run, so
`NoLostWake` and `Park` are untouched, and the kick stays the guaranteed
rebalance), and a steal by an idle CPU inside `sched_alpha.tla`'s Steal
envelope; `sched_tickless.tla`'s Park is unchanged. Witness:
`scheduler.idle_park_steals_before_parking`.

### 9.10 A park that lasts doubles the next (S29-454, 2026-12-31)

The 4 ms re-poll has a price where nothing happens: a guest at its console wakes
each idle CPU 250 times a second to look at nothing. On the Pi (KVM, four CPUs)
that is 9,200 of 11,100 wakes in 10 s, and 7 % of a host core.

The length follows what the CPU meets now (`struct idle_sleep`,
`idle_sleep_next_ns`). A park that lasted until its re-poll doubles the next one,
from 4 ms up to 128 (`TICKLESS_IDLE_DEEPEST` doublings); each park before which a
thread ran here halves it; one that an IPI or a deadline ended without a thread
leaves it. A park over a peer's queued work looks again after 4 ms whatever the
depth, and says nothing about how quiet it is. So a CPU with regular work is back
at the short re-poll after at most five threads, and one that nothing visits looks
eight times a second.

What this rests on is 9.2: placed work announces itself by `IPI_RESCHED`, and a
backlog that arises later is announced by the CPU that runs, each millisecond. The
re-poll finds what neither did. One such case is known: a thread placed on an idle
CPU whose virtual CPU the HOST has stalled. Another idle CPU found it within 4 ms
when it looked. With sleeps of 128 ms that is no answer, so the CPUs that run find it now
(9.12). Bare metal has no such stall.

**A park that long is told while it lasts.** A CPU's idle time was charged at the
end of a park. At 4 ms nobody saw that; at 128 a reader that takes differences
(`prowl`, `/proc/stat`) would show up to 8.5 % of load on a CPU that does nothing.
`CpuSched.idle_clock` is one word that says a park under way too: twice the ns, and
while the CPU is parked twice (the ns less the clock at the start), plus 1. One
word, because with two a reader between them counts the park twice or not at all.
What was told is never taken back (`g_idle_told`).

Measured over ten seconds of a guest idle at its console, from 12 s behind the start,
all four CPUs together: main 742973275 before, this change over it after. Four starts of
each kernel on the Pi (KVM), three on the Mac (HVF):

| the Pi | before | after |
|---|---|---|
| wakes by the re-poll | 9,237 to 9,276 | 1,122 to 1,156 |
| wakes by an IPI | 1,444 to 1,467 | 1,425 to 1,468 |
| wakes by a deadline | 484 to 489 | 480 to 489 |
| of a host core | 5.8 to 6.0 % | 3.4 to 4.0 % |
| ms from power-on to the shell, with the suite, the disk on the Pi's card | 82,373 to 83,304 | 83,039 to 85,469 |
| the same without the suite, the disk in memory | 6,452 to 6,541 | 6,439 to 6,513 |

| the Mac | before | after |
|---|---|---|
| wakes by the re-poll | 6,381 to 6,507 | 842 to 957 |
| wakes by an IPI | 1,101 to 1,139 | 1,171 to 1,237 |
| wakes by a deadline | 322 to 373 | 328 to 406 |
| of a host core | 5.1 to 9.1 % | 3.1 to 3.5 % |
| ms from power-on to the shell, with the suite | 118,647 to 124,416 | 118,467 to 123,381 |

With 9.11 to 9.13 on top (5565cfed4, three starts on each machine): on the Pi 1,097 to 1,130 wakes by the re-poll, 1,107 to
1,130 by an IPI, 489 by a deadline, 3.3 to 3.8 % of a core. On the Mac 857 to 898, 902 to 978 and 792 to 932, 2.9 to
3.4 %, and 120,667 to 125,678 ms to the shell. That the deadlines wake the Mac's guest more often now is 9.13's price.

The counts are the figure to go by. What share of a core an idle guest costs on the Mac
depends on the host as well: three starts of one kernel gave 5.1, 8.8 and 9.1 % with the
same wakes. HVF's slow resume of a CPU that sleeps deeply is why the re-poll is 4 ms and not
100 (9.8), and the start is what it lengthened; at the start the CPUs have work, so the
re-poll stays short there, and the start takes as long as before. 9.8 names this very form
as what would win back the idle cost. The 4 ms were the operator's vote, and so is this.

A start on the Pi's own card is no measure of this. The guest's flushes wait for the card,
and one of them can wait for seconds: a start of the kernel BEFORE the change took 3.33 s
longer in one step, in which one fdatasync of QEMU's lasted 3.27 s. Such starts came with
both kernels. With the disk's image in the Pi's memory none is left: the table's last row
is of twenty starts of each kernel in turn, the one before being main be508a455's.

`specs/sched_tickless.tla` leaves the re-poll out on purpose, for no wake may
depend on it; its length is no part of any proof. Tests: `tickless.idle_depth`
(the rule), `tickless.idle_cpu_sleeps_longer` (a CPU's own idle goes down with
nothing to do and comes back up with a thread each millisecond),
`tickless.idle_time_of_a_park`.

### 9.11 A CPU at rest runs what it wakes (2026-12-31)

9.3's placement meant to keep a thread on a waker that is itself idle ("it runs
the work on its own IRQ-return"). It asked `idle_in_wfi`, which `sched_idle_park`
clears when the WFI ends: before `timerwait_tick` serves the deadline that ended
it, and before the interrupt that ended it is taken. So no wake was ever kept: of
1,627 to 1,632 wakes in 10 s of a guest idle at its console (four starts on the Pi) all went to
another CPU, 510 to 513 of them from an idle one, each with an IPI and the end of
that CPU's own park.

`cpu_rests` asks what decides it: the current thread is this CPU's idle, and its
queue is empty. Then `select_idle_target` answers this CPU, and `ready_on` does not
wake a peer to steal what is about to run here. The thread cannot be slept over:
from an interrupt `need_resched` is set and the return from it switches; from the
park the loop comes round to `sched()`. The second thread of one deadline finds the
queue taken and is placed on an idle peer, as before. This is Linux's
`available_idle_cpu(this_cpu)` in `wake_affine_idle`, which asks the runqueue and not
the idle loop's polling flag.

Measured on the Pi (KVM, the console image, four starts of each kernel, ten seconds
from 12 s behind the start; `main` 742973275 with the terminal branches beside this
change over the same `main`):

| in 10 s, all four CPUs | before | after |
|---|---|---|
| wakes in all | 1,627 to 1,632 | 1,629 to 1,637 |
| of them kept by the CPU that woke | 0 | 511 to 514 |
| parks ended by an IPI | 1,444 to 1,467 | 926 to 962 |
| parks ended by a deadline | 484 to 489 | 485 to 488 |
| parks ended by the re-poll | 9,237 to 9,276 | 9,400 to 9,441 |
| ms from power-on to the shell | 82,373 to 83,304 | 82,815 to 83,417 |

Every wake that an idle CPU makes is kept but the second of two at one time, and a third
of the interrupts between CPUs is gone. What the guest costs the host while it idles
did not fall by anything that four starts can show (5.8 to 6.0 % of a core before, 5.5
to 6.7 % after): the re-poll is most of it (9.10). The gain is that
the thread runs where its deadline fell, with no other CPU to be woken for it.

**With 9.10 the two add up.** One kernel with both, three starts on the Pi, ten seconds each:

| in 10 s, all four CPUs | neither | both |
|---|---|---|
| parks in all | 11,165 to 11,221 | 2,497 to 2,548 |
| ended by the re-poll | 9,237 to 9,276 | 1,064 to 1,123 |
| ended by an IPI | 1,444 to 1,467 | 939 to 946 |
| ended by a deadline | 484 to 489 | 486 to 489 |
| wakes kept by the CPU that woke | 0 | 513 to 514 |
| of a host core | 5.8 to 6.0 % | 3.1 to 3.8 % |

A kept thread takes one step of its own CPU's depth back, which could have held the idle
CPUs at short sleeps; the re-poll's count says that it does not.

Spec: `scheduler.tla`'s `NotifyWFIPeer` no longer wakes a peer for the one thread of
an awake CPU that runs none (`TakesItself`); `LatencyBound` holds through `Resume`.
With one thread that action is never enabled any more, so `scheduler_liveness_busy.cfg`
keeps one CPU busy for good: a thread woken onto it runs only if a peer is told, and
`scheduler_buggy_busy.cfg`, where nobody is, violates `LatencyBound`.
Witnesses: `timerbase.a_cpu_at_rest_runs_what_it_wakes`,
`timerbase.a_small_cpu_at_rest_runs_it_too`,
`timerbase.two_that_wake_at_once_run_at_once`.

### 9.12 A CPU that does not come (S29-834, 2026-12-31)

A host may leave a virtual CPU unrun for as long as it likes: another program has its
core, or macOS holds it. Such a CPU takes no interrupt, stays marked idle if it was, and
has no tick. Everything in 9.2 that says "is told, and comes" is untrue of it, and until
9.10 an idle CPU that looked every 4 ms covered for part of that.

**Its queue.** `sched_notify_idle_peer` began at the CPU's neighbour each time. A deaf one
there was told each millisecond, for ever, and no other. And a tick asked about its own
CPU's queue alone, so that a thread placed on a deaf CPU, or queued behind the one it
runs, was known to nobody who could act.

**What is known of a CPU is kept with that CPU** (S29-841). It is two times. `called` is when
another CPU first called it since it marked itself idle (or its own timer did, for a deadline:
below), and `ran` is its last tick or the end of its last sleep. Whoever calls an idle CPU, because it placed a thread there or has
work of its own, writes `called` and then sends the interrupt. Only the marking clears it,
and that comes before the CPU looks at the queues. So a CPU that sleeps and was called has
an interrupt on its way (`specs/sched_call.tla`), and two things follow. Nobody has to call
it again, so the next one who has work calls another. And once the call is 0.9 ms old
(`SCHED_CALL_NS`) that CPU does not come, for one that its host runs is there within
microseconds, and under HVF within 0.85 ms when it slept long (9.8). Ticks are at least 1 ms
apart, so each one can tell for those that the last one called.

The tick of every CPU that runs a thread asks this of its peers. An idle one that was called
a while ago, or a busy one that has had no tick for 2 ms (`SCHED_LATE_NS`), is late if its
queue holds work that another could take. Then an idle CPU is called, another one at each
tick, and its `try_steal` asks every queue.

**When no idle CPU comes** (S29-837). With one CPU idle, and that one deaf, there was
nobody to call. Worse, it was the only one marked idle, so that each wake placed its
thread there. Two rules end that:

- Nothing is placed on a CPU that was called and has not come (`select_idle_target`), but from
  a CPU that is late itself (below).
- When every idle CPU was called, a while ago, and a thread still waits on one of them, the
  CPU whose tick it is takes it into its own queue, busy as it is (`help_late_peers`,
  `take_over`). There it gets its turn. With several such queues it takes one at each tick, so
  that others which are busy get their share.

With N CPUs the word reaches one that hears by tick N - 1, and by tick N if the thread waits
behind another that its CPU was running: that one counts as late only when it has had no tick
for 2 ms. With none that hears the thread
is in the busy CPU's queue by tick N, and one tick later for each other thread that waits so
(`specs/sched_deaf.tla`). Those ticks need not follow one another: a busy CPU that its own
host stops now and then goes on where it was. On one that is run, with four CPUs, they are
4 ms, the shortest that an idle CPU sleeps. So while any CPU runs a thread, the length of a
sleeping one's park decides nothing here.

An earlier form kept all of it with the CPU that looks: whom it had told, what its last tick
had seen, whom it had given something. And a CPU that emptied the queue of an idle one took
away that one's mark. Three reviews and a model each found another way in which such a
memory outlives what it is about (S29-838, S29-840, S29-841).

**Its deadlines** (S29-845). A sleeper lies on the timer base of the CPU that it fell asleep on,
and that CPU's timer serves it. A CPU that its host does not run serves it when the host lets it,
130 to 190 ms late on the Pi with one CPU held. Nobody else could, and the sleeper stayed there: with
every other CPU computing, a round of a thousand sleeps had about fifty such wakes. That came with
the timer base of each CPU (C8b, 2026-11-03). Before it one list held all the sleepers, every CPU's
tick walked it, and every idle CPU set its timer for the nearest deadline of all, at the price of one
lock for everybody. Moving the sleeper to a busy CPU at each late wake halved the rounds that had any, and no
more. The late CPU has come when it does that. It marks itself idle, is the only idle one, and gets
the sleeper back at its next wake, until the host stops it again.

So a deadline is no CPU's alone (`note_late_peers`, `serve_late_peers`). When the earliest one of a CPU is more
than two ticks past (`SCHED_LATE_NS`), whoever is awake wakes everybody there whose time has
come, at its tick or at the end of its sleep. That costs a look at one word of each other CPU, and no
wake of its own. While any CPU runs a thread, a sleeper is woken 3 ms late at most because of its CPU.
Then it waits for its turn as any thread does: where every CPU that is run computes, for up to what is
left of a slice. In a guest at rest it is late until any other CPU wakes next.

The CPU that let the deadline pass was called by its own timer then. That is noted as a call that is
2 ms old, over any later one, and an interrupt is sent with the first, so that nothing is placed there
until it has come. The two locks on the way, of the other CPU's base and of the sleeper's Rendez, are
only tried. The CPU that holds one may be the very one that is not run, and what is left is found at
the next look. The lock of the base is let go before the wake: the late CPU, come at last, would wait
for as long as that takes.

Each look has one order. First the CPU finds out whether it is late itself. Then it notes every other
one that is, then it wakes its own sleepers and theirs, and the interrupts go out last. So no sleeper of
a late CPU, this one's included, goes to another that is as late, and none waits for the interrupt of
another one's wake.

**A CPU calls another when it holds no lock** (S29-845, S29-847). In a guest the interrupt to another
CPU is a way out to the host, and a busy one lets another program run then: on the Pi beside four
busy loops the CPU that sends it stops there for 4 to 22 ms. Until 2026-12-31 it held the lock of the
Rendez meanwhile. The CPU that it had called ran the sleeper within 20 us, and the sleeper waited for
that lock to leave its sleep. `wake_rendez_waiter` lets go of it before `ready()` now. In between the
thread is RUNNABLE, in no queue, and the waker's alone, which has IRQs masked. In a journal of the late
wakes there 88 of 130 had waited so, and none of 101 since. Of 15,000 sleeps beside each of one, two and
three computing threads 58, 58 and 56 were over 6 ms late, and then none, 6 and 26.

That lock is one of many. A thread that is woken from a poll list takes the list's lock on its way out, a
futex waiter waits until the waker is done with its record, and what a 9P client or a dying group wakes
wants a lock that the waker has. So no caller has to think of it. `sched_call_cpus` sends the interrupt at
once only for a thread that holds no lock. Else the thread owes it (`Thread.calls_owed`, a bit for each
CPU), and sends it when it lets go of the last one (`spin_preempt_dec`). It is not switched out in
between, so no call waits for a thread that does not run. Three things go with that:

- Whoever waits for another CPU with a lock held sends first (`spin_waits`): in `spin_lock`, where a wake
  waits for its sleeper's switch, and where the page pool waits for what is under way. The CPU that is
  waited for may wait for the one that is owed the call.
- An interrupt handler counts from what the code held that it interrupted (`Thread.irq_locks`), and
  leaves nothing behind. That code may hold its lock for long, and would call late for the handler. A
  tick, which takes a lock of its own each time, also sends what that code owes: so a hold with IRQs on
  delays a call by a tick at most.
- What is owed to several CPUs goes out as one interrupt to all of them (`gic_send_ipis`). Each was
  noted as called when the call was made. With an interrupt for each, a host that stops the caller at the
  first would leave the others asleep, and passed over by everybody.

The CPU that is called comes later by what is left of the caller's hold, and two calls to it in one
hold are one. A byte to another thread and back beside four busy loops on the Pi
(`cpubench echo`): how many of 45,000 trips took over 6 ms, beside none, one and two computing threads.
Each figure is the mean of two runs, of four in the second row.

| kernel | over a futex word | over two pipes |
|---|---|---|
| main (46904bb62) | 58 / 76 / 105 | 468 / 230 / 101 |
| with all but this rule (c84a68fb3) | 83 / 67 / 86 | 136 / 114 / 56 |
| with it (2c3f3d14d) | 5 / 3 / 10 | 11 / 13 / 20 |

A CPU that comes late all the same gives the sleeper away. One of its own deadlines is long past when it
looks, or another CPU has served that one and called this one 2 ms ago or more, by the note. During that look
it does not count as at rest (`came_late`), so what it wakes goes to an idle peer. And for 0.9 ms
behind it (`late_at`; `SCHED_CALL_NS`, for as long as a called CPU may be on its way) it takes
nothing from a CPU that was called just now. Before, it gave the thread
to an idle peer, went idle itself, and its own look for work took the thread back before the peer
had come: 235 of 248 late wakes on the Pi with one CPU held ended so, 12 on the peer. It does not ask
whether that one is marked idle: one that has come, and has not looked at its queue yet, no
longer is. What waits on any other peer it takes, for that is nothing it gave away (S29-836).

A time ends that, and not the next look (S29-849). Where the one-shot ends a sleep, KVM delivers its interrupt
though the end of the sleep has armed the timer anew: a tick, about 1 us behind the look, at every such
wake in the log. That found nothing late, and while it ended the matter the CPU took its sleeper back at once.
The suite with four CPUs did not see it, for there an interrupt from another CPU ends the sleep in question.
The giving away is another matter, and is over with the look. What this CPU is in time for it keeps, however
close behind: given away as well, it would wait behind the late one on a CPU that may not come, or
wake another.

**What a host's timer may take** (S29-850). At a tick a CPU is late for a deadline that is 2 ms past. At the
end of a sleep it allows itself more: half of what it was to sleep, 10 ms at most (`host_slack`,
`SCHED_SLACK_NS`). macOS ends any ordinary wait late by up to that, to end several at once, and under HVF the
sleep of a virtual CPU is such a wait. On the Mac (27.2.1, M2) without a guest waits of 4, 8 and 32 ms ended
2.0, 4.0 and up to 10.0 ms late, and an idle CPU of a guest slept 6 ms when it had asked for 4, and 12 for 7 to 8.
That CPU is run. Without the allowance it gave each of its sleepers to another one, which had to be woken for
it and would have been as late the next time: in most rounds of the tests, which is how the first start of
this section on the Mac found it. QEMU's main loop, which waits for it, rounds up to a whole
millisecond first, and so up to 1.5 ms come on top of the half; the 2 ms hold that too. Of 144 such sleeps 117 were over 2 ms
late, and one was later than the allowance. A CPU that its host does not run may hide behind that once, for 12 ms at
most: what ended over 2 ms late it takes for a coarse timer's doing (9.13), and allows nothing at the next sleep. The allowance is for the CPU's word about itself. For the deadlines of others 2 ms stay
the measure: whoever is awake can serve them at once, whatever the reason.

A CPU that knows its timer to be coarse asks for less to begin with, and is allowed nothing (9.13).

With more late sleepers than idle CPUs the rest go to one that was called just now, each
behind another. Here they would be late at every wake, there they wait once. That is for the
sleepers alone, and not for what this CPU wakes otherwise. If the peer does not come either,
the park is one over a peer's backlog, and after 4 ms this CPU looks again. By then the peer
counts as one that does not come. So this CPU takes back what waits there, and puts nothing
more there. With no CPU idle the sleeper stays with the late one, which runs it now. If the host
stops that CPU again, a busy one serves the next deadline.

**What stays,** and waits for the host:

- A thread that a deaf CPU has as its current. It is in no queue, and no other CPU can take it.
- What waits behind such a thread, or on a CPU that was stopped between the end of its sleep
  and the look at its queue, for as long as no idle CPU hears. Neither is marked idle, and a
  busy CPU takes from those alone: the queue moves by its own CPU's ticks when the host runs
  that CPU.
- A sleeper whose CPU was stopped while it held the lock of its timer base, or whoever holds that
  of its Rendez. One whose waker was stopped before it had put it into a queue. And one whose CPU was
  stopped before it had switched away from it (`on_cpu`): nobody else has its registers.
- Whoever wants a lock whose holder was stopped. No call does that any more, but a host may stop a CPU
  anywhere, at its own timer too. And a handler's call may, under a lock of the code that it
  interrupted.
- A CPU whose oldest deadline is one of a sleeper that something else has woken and that has not left
  its sleep yet, for one of these reasons. It counts as late until then and gets nothing placed on it,
  though it comes.
- A CPU that was called, while the host stops the one that called it between the note and the
  interrupt. Others pass it over, and it sleeps on until that one runs again or its own next
  look. (The kernel itself does not switch there: from the one to the other IRQs are masked, or a lock
  is held.)
- The queue of a CPU that was stopped while it held the lock of that queue. Nobody can look into
  it, and whoever places a thread there waits for the lock.

Measured on the Pi (KVM, four CPUs of four cores): a thread that sleeps 1 ms a thousand
times beside one and beside two computing threads (`cpubench latency`), and how late it
runs. `main` is 1e9dd67b1, "with all" this branch with 9.10, 9.11 and this section, but for
the rules of "When no idle CPU comes" (356bb3f69). Each figure is the median over rounds, of the 99th percentile of a round and of
its worst wake.

| the host | kernel | rounds | p99, beside one / two | worst, beside one / two |
|---|---|---|---|---|
| nothing else runs | main | 30 | 35 / 38 us | 0.08 / 0.42 ms |
| | with all | 30 | 27 / 28 us | 0.07 / 0.07 ms |
| four busy loops | main | 120 | 11.3 / 14.0 ms | 17.3 / 18.0 ms |
| | with all | 90 | 0.04 / 0.13 ms | 7.4 / 10.5 ms |
| one guest CPU held (0.4 % of a core) | main | 120 | 38 / 48 us | 0.35 / 0.86 ms |
| | with all | 90 | 28 / 33 us | 0.07 / 0.59 ms |

The held CPU does not show in medians, for the sleeper has to meet it first. Rounds in
which ten or more of the thousand wakes were over 20 ms late: main 12 of 120, with 9.10
and 9.11 alone 12 of 60, with the first half of this section 14 of 60, with both none of
90. Rounds with any such wake: 46 of 120, 15 of 60, 18 of 60, 10 of 90.

The rules on deadlines and on calls came later. `main` is 46904bb62 here, 15 rounds of each, and "with
all" c84a68fb3 and 2c3f3d14d together, which differ in the last rule and are alike in this. The 99th
percentile and the worst wake of a round, medians, in ms, and the highest wake of all rounds behind them.
Where two are given the two runs differ.

| the host | kernel | rounds | beside one | two | three |
|---|---|---|---|---|---|
| four busy loops | main | 15 | | 14.0 / 18.0 (22) | 0.3 / 11.0 (21) |
| | with all | 90 to 180 | 0.04 / 3.4 (6.7) | 0.06 / 3.8 (8.3) | 0.8 / 7.9 (10.4) |
| one guest CPU held | main | 15 | | 0.04 / 2.3 (182) | 129 / 163 (190) |
| | with all | 15 to 45 | 0.03 / 0.1 (2.7) | 0.03 / 0.7 (3.7) | 0.04 and 5.5 / 1.0 and 7.2 (7.7) |

On the busy host the gain is 9.11's: a thread that stays on the CPU that woke it does not
wait until the host runs another one. With 9.11 alone the 99th percentile beside one and
beside two is 0.14 and 0.77 ms, with 9.10 alone 11.8 and 14.0 (one run of each). The worst
wakes there are the host's own turns.

**What it costs an idle guest.** Two threads that are woken at one time go to two CPUs now. Before,
the second was put behind the first on a CPU that was still marked idle, and its interrupt ran
into the first one's: 1,117 threads placed on another CPU in ten seconds, and 948 interrupts there.
Now it is 1,125 and 1,125. So the CPUs of a session at rest wake about 2,700 times in ten seconds
where 9.11 has 2,500, and `main` 11,200. Of a host core that is 3.4 to 3.9 %. The rules on
deadlines and on calls did not change it: six starts, three before them and three with them.

How it was found: `cpubench`'s four computing threads took 146 ms in one start on the
Mac and 38 to 43 in sixteen others. That itself was the host. The kernel before both changes
does it as well: a hundred rounds behind a rest gave a median of 93 ms and a worst of
299 (with the changes 105 and 400). In the slowest stretches macOS's own account has as
little as 15 % of the guest's time on fast cores, where the median has 49 to 65, and up to
1.4 of its threads waiting for a core. In the start in question another tree's test
programs were being compiled beside it. `cpubench scale` says now how long the CPUs were
idle while the threads ran: CPUs that slept and CPUs that were slow look alike without it.

Tests: `scheduler.a_deaf_peer_keeps_no_kick`, `a_deaf_peers_thread_is_fetched`,
`a_deaf_peers_backlog_is_fetched`, `nobody_comes_for_a_deaf_peers_own`,
`a_busy_cpu_takes_a_deaf_peers_thread`, `a_busy_cpu_takes_it_when_nobody_comes`,
`a_late_cpu_takes_a_busy_peers_backlog`, `a_cpu_that_comes_is_seen_to`,
`a_busy_cpu_serves_a_long_past_deadline`, `an_idle_cpu_serves_a_long_past_deadline`,
`timerbase.a_cpu_that_comes_late_gives_its_thread_away`. These and the two of `timerbase` below sleep in real
time. The others go by a clock of the test's own, so that no host has a say in them. How many looks it takes:
`the_idle_are_told_before_a_queue_is_taken`, `a_second_late_queue_costs_one_look_more`,
`one_that_has_been_by_is_told_again`, `a_held_lock_costs_a_look_alone`, `a_pause_costs_no_look`,
`one_that_was_called_just_now_is_waited_for`. Where a thread goes:
`a_called_cpu_gets_nothing_more`, `a_late_cpu_takes_nothing_back`.
When another CPU serves a deadline, what it does not wait for, and what it holds while it wakes:
`a_long_past_deadline_is_anybodys`. Where the sleeper goes then: `no_sleeper_goes_to_a_cpu_that_is_late`,
`a_cpu_whose_deadline_was_served_came_late`, `a_look_in_time_keeps_when_a_cpu_came_late`,
`timerbase.a_cpu_that_came_late_keeps_what_it_wakes_in_time`. What a coarse timer may take:
`a_long_sleep_may_end_later`, `timerbase.a_cpu_whose_timer_is_coarse_keeps_what_it_wakes`. When a CPU calls another:
`a_waker_stopped_at_its_call_holds_up_nobody`, `torpor.a_waker_stopped_at_its_call`,
`a_handler_calls_under_an_interrupted_lock`, `who_waits_calls_first`, `calls_owed_together_are_one`.

### 9.13 A timer that is coarse (S29-851, 2027-01-01)

9.12 says what macOS does to a wait, and why a CPU that sleeps through it is not late. The sleeper is
late all the same. On main nobody saw much of that: an idle CPU asks for 4 ms at most, so 2 ms is
about the worst. With the longer sleeps of 9.10 a CPU may wait for the whole of it in one piece, and half
of 20 ms is 10. Measured in a guest on the Mac, 50 sleeps of each length, started as the app does it
(Apple's interrupt controller, GICv3); how late they ended, in ms, median and latest:

| asked | main f18b6ed64, the worst of three rounds | with 9.10 (3f9efaa1b), two rounds |
|---|---|---|
| 4 ms | 1.95 / 2.13 | 2.03 / 2.12 and 1.88 / 2.12 |
| 8 ms | 1.01 / 1.90 | 1.03 / 1.96 and 1.00 / 2.05 |
| 16 ms | 0.86 / 2.07 | 0.94 / 3.99 and 2.04 / 3.47 |
| 32 ms | 1.05 / 1.94 | 1.84 / 7.05 and 2.08 / 7.94 |

Few of them meet a CPU that has slept long, for the guest's own threads wake it now and then.

So a CPU finds out what timer it has (`idle_sleep_ended`). A sleep that its one-shot ended says by how much it
was late, and over a quarter of the sleep, or over 2 ms, is what no exact timer does. Over 2 ms, and not
half of what a coarse one may take: a CPU that is awake serves the deadline at 2 ms and calls this one, which then
never learns how long it would have slept. From then on it asks for less when a deadline is ahead
(`idle_sleep_plan`, `early`): two thirds of what is left, and from 30 ms on 10 ms
less. Late by half, that is just in time. If it comes earlier the CPU asks again for what is left. It never
asks for less than 0.5 ms to come early, but for the rest in one piece. The re-poll is bounded by the same rule:
one that came late would come behind the deadline too. For the re-poll itself nobody waits, and it may
come as late as it likes.

A host that was only busy leaves the same mark, and the CPU is wrong about it until eight sleeps have
ended in time (`TICKLESS_IDLE_DOUBTS`). That costs up to four wakes more at each deadline meanwhile. A sleep below
2 ms raises no doubt, for a quarter of it is little. But it takes from one: asking for less makes short
sleeps of long ones, and a CPU whose sleeper comes every 2.5 ms would have no others.

A CPU that asked for less has allowed for its timer. So behind such a sleep it is late 2 ms after the deadline, as at a
tick, and `host_slack` is for those that do not know their timer yet.

Measured with it, started as the app does it, 4,000 sleeps with each kernel, in four rounds of all six lengths. How
late they ended, in ms: the rounds' medians, and the latest of all.

| asked | main b2241152b | with this section (a41641963) |
|---|---|---|
| 1 ms | 0.51 to 0.52 / 3.24 | 0.01 to 0.02 / 2.64 |
| 2 ms | 0.93 to 1.02 / 1.62 | 0.01 to 0.03 / 9.64 |
| 4 ms | 1.49 to 1.98 / 7.71 | 0.01 to 0.03 / 1.84 |
| 8 ms | 0.88 to 1.01 / 17.33 | 0.02 to 0.04 / 3.63 |
| 16 ms | 0.76 to 0.90 / 13.46 | 0.02 to 0.04 / 7.30 |
| 32 ms | 0.78 to 0.97 / 17.09 | 0.02 to 0.05 / 6.63 |

The latest ones are the Mac's own (S29-852). Over 2.5 ms late were 11 sleeps with main and 14 with this, and 23 of the
25 meet a stall that two programs on the Mac saw beside the guest, a critical timer and four ordinary threads that wait as
its CPUs do; at random times 0.1 would. Without any guest those threads were late 36 times in 55,859, by up to
18 ms. The two that are left met the lines that the kernels of this measurement print, CPU 0 with IRQs masked.
Nor does a guest with this kernel make the Mac stall: in four guests of 8,000 sleeps, the two kernels in turn, the
critical timer counted 7.1 and 9.2 stalls a minute beside this one (5565cfed4) and 2.0 and 50.6 beside main's
(5352d5d81), with the Mac's own load.

What it costs are wakes: for a deadline the CPU wakes two or three times now. An idle guest on the Mac wakes 2,627 to 2,745
times in ten seconds, where it was 2,096 to 2,164 without this section, and 7,869 to 7,968 on main.

Why here and not in the host: under Apple's controller the vCPU waits inside `hv_vcpu_run()`, and nothing that
QEMU asks of its own timers reaches it. A thread with a time constraint would be woken to the
microsecond, and the guest's four CPUs would then be real-time threads of the Mac whatever they run.

The model of the park (`specs/sched_tickless.tla`) leaves the one-shot out. A sleep that ends before its
deadline is a wake with nothing to do, as the re-poll is, and the CPU parks again with a new one.
Tests: `tickless.coarse_timer` (the arithmetic, and what tells), `tickless.a_doubt_ends`,
`timerbase.a_cpu_learns_that_its_timer_is_coarse`. `scheduler.a_tick_has_no_timer_to_allow_for` holds that a tick allows nothing.

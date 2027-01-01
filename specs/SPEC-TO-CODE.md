# Spec-to-code mapping

For each TLA+ spec, this file maps each action / invariant to a source location. **Honest status (RW-10, 2026-06-11):** the CI currency-gate planned at Phase-2 close was never built — `make specs` runs each module's default clean cfg and fails on TLC failure, but nothing verifies these mappings automatically and nothing runs the buggy-cfg set; both remain manual discipline (the tiered spec-gate runner is a tracked task). Line numbers in older sections drift; each section's **Currency note** records what moved since it was written.

Per `CLAUDE.md` Spec-first policy: if the four (spec, technical reference, code, user reference) disagree, **the spec wins**.

---

## scheduler.tla — P2-Cg/H impl mapping (SMP discipline lifted to spec)

> **Currency note (RW-10, 2026-06-11).** The P4-Ic6 subsections below describe
> `g_bootcpu_idle` + its deadlock-path dispatch as landed — that mechanism was
> **RETIRED** by the SMP redesign (#863, deep-smp-review 2026-06-05): the
> off-tree boot-CPU idle was the #860 root cause and is replaced by the
> per-CPU **pinned in-tree idle** (`cpu_pinned`; `kernel/sched.c` keeps the
> history in comments at :396/:817/:973). The as-built migration/idle model is
> pinned by `sched_alpha.tla` (the gating model) + `sched_oncpu.tla` (the
> diagnostic) — see their sections at the end of this file. Line numbers in
> this section are P2/P4-era (`try_steal` is now ~:788). scheduler.tla's
> wait/wake + IPI-ordering actions still map as written.

Status: **wait/wake proven; SMP runqueue + IPI ordering proven; LatencyBound liveness proven (P2-H, minimal universe); full-universe per-thread fairness deferred to Phase 5+**. Models thread state machine + per-CPU dispatch + cross-CPU work-stealing (`Steal`) + per-(src,dst) FIFO IPI delivery (`IPI_Send` / `IPI_Deliver`) with state-consistency, wait/wake-atomicity, no-double-enqueue, FIFO-ordering, and "every runnable thread eventually runs" invariants. Proves `NoMissedWakeup` (ARCH §28 I-9), `NoDoubleEnqueue` (ARCH §8.4), `IPIOrdering` (ARCH §28 I-18), and `LatencyBound` (ARCH §28 I-17) under the correct primitives + fairness assumptions; produces a counterexample for each under the corresponding buggy primitive (or, for LatencyBound, fairness drop). Does NOT yet model EEVDF deadline math (post-P2-Cg, deferred to Phase 5+).

**P2-H spec change**: `Steal` precondition tightened — `current[stealer] = NULL` added so only an idle CPU steals. Without it, the spec admitted a steal-back-and-forth lasso (two busy CPUs trade a thread) that doesn't occur in the impl (since `try_steal` is only called from `pick_next` inside `sched()`, which runs only when the calling CPU is between releasing prev and picking next). The refinement closes the spurious lasso at the spec level. Safety state-space numbers below shifted slightly post-refinement.

Safety: TLC-clean at `Threads = {t1, t2, t3}, CPUs = {c1, c2}, MaxIPIs = 2` — 10188 distinct states explored; depth 17.
Liveness: TLC-clean at `Threads = {t1, t2}, CPUs = {c1}, MaxIPIs = 1` — 23 distinct states; depth 5.

| Config | Flag | Invariant / Property | Result | Distinct |
|---|---|---|---|---|
| `scheduler.cfg`              | safety-only             | `Invariants`          | clean (3T × 2C) | 15840 |
| `scheduler_liveness.cfg`     | Spec_Live + SF          | `Invariants` + `LatencyBound` | clean (2T × 1C) | 23 |
| `scheduler_liveness_wfi.cfg` (P3-G; P4-Ic6-cfg) | Spec_Live_Wfi + SF on WFI path | `Invariants` + `LatencyBound` | clean (1T × 2C) | 1008 |
| `scheduler_liveness_busy.cfg` (S29-831) | Spec_Live_Busy, one CPU busy for good | `Invariants` + `LatencyBound` | clean (2T × 2C) | 102 |
| `scheduler_liveness_hwake.cfg` (P4-Ic6-spec) | Spec_Live_Hwake + SF on Wake | `Invariants` + `LatencyBound` + `HardwareWakeProgress` | clean (2T × 1C) | 23 |
| `scheduler_buggy.cfg`        | `BUGGY = TRUE`          | `NoMissedWakeup`     | violation (depth 6) | 101 |
| `scheduler_buggy_steal.cfg`  | `BUGGY_STEAL = TRUE`    | `NoDoubleEnqueue`    | violation (depth 4) | 40 |
| `scheduler_buggy_ipi.cfg`    | `BUGGY_IPI_ORDER = TRUE`| `IPIOrdering`        | violation (depth 6) | 442 |
| `scheduler_buggy_starve.cfg` | Spec (no fairness)      | `LatencyBound`       | stuttering (depth 3) | 23 |
| `scheduler_buggy_wfi.cfg` (P3-G) | Spec_Live (no WFI fairness) | `LatencyBound` | stuttering (depth ~16) | 3888 |
| `scheduler_buggy_busy.cfg` (S29-831) | Spec_Live_Busy_Untold (no peer is told) | `LatencyBound` | violation | 14 |
| `scheduler_buggy_hwake.cfg` (P4-Ic6-spec) | Spec_Live (no SF on Wake) | `HardwareWakeProgress` | stuttering (depth 4) | 23 |

| Spec action | Source location | Notes |
|---|---|---|
| `Init` | `kernel/proc.c::proc_init` + `kernel/thread.c::thread_init` + `kernel/sched.c::sched_init(0)` | Bootstrap: kproc PID 0 + kthread TID 0 RUNNING on CPU0. cond=FALSE, waiters={} initial. P2-Cd: per-CPU `g_cpu_sched[]` initialized one CPU at a time as secondaries come online. |
| `Yield(cpu)` | `kernel/sched.c::sched()` (RUNNING-state branch). **Also: timer-IRQ-driven preempt path** (P2-Bc): `arch/arm64/timer.c::timer_irq_handler` → `sched_tick` → sets `g_need_resched[cpu_idx]` when slice expires → `preempt_check_irq` (called from `arch/arm64/vectors.S` IRQ-return) → `sched()` performs the same RUNNING → RUNNABLE+insert+pick-next transition. The spec's Yield is non-deterministic; cooperative yield (sched() called from kernel code) and involuntary preempt (sched() called from preempt_check_irq) are observably indistinguishable. The atomicity that matters for NoMissedWakeup is preserved by sleep()'s spin_lock_irqsave bracketing the WaitOnCond body — preempt cannot fire mid-WaitOnCond. | |
| `Block(cpu)` | `kernel/sched.c::sched()` (SLEEPING-state branch) | Caller-set state SLEEPING; sched() leaves prev out of run tree. P2-Bb path is via sleep(); generic Block usable for postnote stop / etc. at Phase 2 close. |
| `Wake(t)` | (deferred — generic non-cond wake) | At P2-Bb, all wakes go through wakeup(r) → ready(t). Generic Wake(t) lands when notes / signals at Phase 5. |
| `Resume(cpu)` | implicit in `kernel/sched.c::pick_next` + `per_cpu_main` idle loop | Idle CPU pick-up. P2-Cdc: secondaries' `for(;;){sched(); wfi;}` loop is the explicit Resume — sched() picks any runnable thread from the per-CPU run tree (pick_next) or steals from a peer (try_steal), then runs. WFI returns on IPI_RESCHED (or any architectural event) and the loop body re-enters sched(). |
| `WaitOnCond(cpu)` | `kernel/sched.c::sleep(r, cond, arg)` | **The atomic protocol.** Under `r->lock`: `cond(arg)` check; if FALSE, `r->waiter = current` + `current->state = THREAD_SLEEPING` + `current->rendez_blocked_on = r`; drop spinlock; `sched()` (which sees state SLEEPING, leaves prev out of run tree). Resume reacquires `r->lock` and re-checks. P2-Cf adds the on_cpu spin in wakeup() to close the SMP wait/wake race; the spec abstracts this via atomic actions (no half-saved intermediate state). |
| `WakeAll` | `kernel/sched.c::wakeup(r)` | **The atomic publish.** Under `r->lock`: clear `r->waiter`, transition `THREAD_SLEEPING → THREAD_RUNNABLE`. Behind it, with IRQs masked, `ready(t)`: in between the thread is in no queue and no other CPU can find it, so the two are one step here. Producer must have set cond TRUE before calling (or rely on wakeup's lock acquisition for the happens-before edge). Single-waiter version of multi-waiter spec. P2-Cf: wakeup() spin-waits on waiter's `on_cpu` flag before transitioning state — closes the SMP race where a peer could pick a half-saved ctx mid-`cpu_switch_context`. The spin is impl-level enforcement of the spec's atomic action. |
| `BuggyCheck(cpu)` | (none — bug class statically prevented) | The bug requires splitting cond check from sleep transition; in `sleep()` both happen inside one `while (!cond)` body under `r->lock`. |
| `BuggySleep(cpu)` | (none) | Same as above. |
| **`Steal(stealer, victim)`** *(P2-Cg)* | `kernel/sched.c::try_steal` | **Cross-CPU work-stealing.** Stealer holds its own `cs->lock`; calls `spin_trylock` on each peer's `cs->lock` in turn. On success, walks bands top-down, picks first non-empty band's thread, calls `unlink(peer, stolen)`, releases peer's lock. The key moves with the thread. Atomic at the spec level; the impl's two-lock window is observably indistinguishable from a single atomic step because no other CPU can read victim's tree mid-unlink (peer's spin_trylock fails). Spec omits vd_t (deferred). |
| **`BuggySteal(stealer, victim)`** *(P2-Cg)* | (none — bug class statically prevented) | Bug = adding to stealer's runq without removing from victim. The impl's `try_steal` always calls `unlink(peer, stolen)` before it returns the thread; no code path exists that adds without removing. The static prevention is the lexical structure of `try_steal`. |
| **`IPI_Send(src, dst)`** *(P2-Cg)* | `arch/arm64/gic.c::gic_send_ipi` | **GIC SGI send.** Writes `ICC_SGI1R_EL1` with TargetList encoding `(sgi_intid << 24) \| (1 << target_cpu_idx)`. Sequence-number tracking is conceptual — the GIC has per-(SGI ID, recipient) pend bits with edge-trigger semantics, which collapse multiple sends of the same SGI to one delivery. The spec models per-pair monotonic seq-numbers because IPI ordering is what matters at the protocol level; whether the underlying transport collapses or queues is an impl detail. v1.0 callers: `kernel/test/test_smp.c::smp.ipi_resched_smoke`, `smp.work_stealing_smoke`. P5+ callers: scheduler wakeup() to a sleeping CPU, TLB shootdown, etc. |
| **`IPI_Deliver(src, dst)`** *(P2-Cg)* | `kernel/smp.c::ipi_resched_handler` (per-type handler dispatched by `arch/arm64/gic.c::gic_dispatch`) | **GIC SGI delivery.** `gic_dispatch` reads `ICC_IAR1_EL1` to get INTID, looks up the registered handler by INTID, invokes it, then `ICC_EOIR1_EL1`. For IPI_RESCHED at v1.0, the handler increments a per-CPU counter and returns. The "consume head of FIFO" semantics is enforced by the GIC's edge-trigger + arbitration: SGIs of the same INTID + same priority are processed in send order per ARM IHI 0069 §11.2.3. |
| **`BuggyIPI_Deliver(src, dst)`** *(P2-Cg)* | (none — bug class statically prevented) | Bug = handler processes IPIs out of send order. The GIC SGI hardware enforces FIFO per (src, INTID, dst) at equal priority; impl-level handler does not buffer or reorder. If future IPI types are introduced at distinct priorities (TLB shootdown urgent, etc.), this static prevention degrades to "FIFO per (src, type, dst)" rather than "FIFO per (src, dst)" — the spec would need refinement to per-type queues at that point. |

| Spec invariant | Source enforcement |
|---|---|
| `StateConsistency` (RUNNING ⇔ some CPU's current) | `sched()` + `sleep()` + `wakeup()` update state under their respective locks. P2-Cd: per-CPU run-tree lock serializes per-CPU updates. P2-Cf: `on_cpu` flag closes the cross-CPU half-saved race. |
| `NoSimultaneousRun` (RUNNING on ≤1 CPU) | One thread is RUNNING ⇒ it's some CPU's `current_thread()` (TPIDR_EL1). The TPIDR_EL1 register is per-CPU; cross-CPU "I'm running this thread" claims are mutually exclusive by hardware. Steal does not violate this — stolen threads are RUNNABLE in the victim's runq, not RUNNING. |
| `RunnableInQueue` (RUNNABLE ⇔ in some runq) | `ready()` is the only entry to RUNNABLE; sets state + inserts into per-CPU run tree. `sched()` pick_next removes prev RUNNING-→-RUNNABLE-→-tree (via insert_sorted) and pulls next out (RUNNABLE-→-RUNNING). |
| `SleepingNotInQueue` (SLEEPING ⇒ no runq + no current) | `sleep()` sets state SLEEPING ONLY after `sched()` has switched the thread off-CPU and pick-next has not re-inserted (the SLEEPING-state branch of sched() is the no-op insert). |
| `NoMissedWakeup` (cond=TRUE ⇒ waiters={}) | `sleep()`'s cond check + waiter-add + sleep transition all happen inside one `while (!cond)` body under `r->lock`. `wakeup()`'s waiter-clear + cond is set by caller, both observable to sleep's resume re-check. The atomicity defeats the missed-wakeup race — proven in TLC, enforced at compile time by the lexical structure of `sleep()`. |
| **`NoDoubleEnqueue`** (thread in ≤1 runq) *(P2-Cg)* | `try_steal`'s `unlink(peer, stolen)` call before it returns the thread ensures the thread leaves victim's tree before joining caller's. The unlink is unconditional in the success path; no code path adds-without-removing. Plus, `ready()` is the only public insertion entry; it does not check "already in some other runq" — soundness rests on callers (sched, wakeup, try_steal) maintaining the invariant. |
| **`IPIOrdering`** (head of queue = next-expected delivery seq) *(P2-Cg)* | GIC SGI hardware: per-(src, dst, sgi_intid) pend bit; edge-trigger; same-priority SGIs are arbitrated FIFO per ARM IHI 0069 §11.2.3. The `gic_dispatch` ACK-and-call path consumes one pending SGI at a time; subsequent SGIs are processed in arbitration order. v1.0 has only IPI_RESCHED, so the invariant is trivially per-pair FIFO. P5+ multi-type IPIs would refine to per-(src, type, dst) FIFO. |
| **`LatencyBound`** (every RUNNABLE thread eventually runs) *(P2-H, ARCH §28 I-17)* | Three-layer impl enforcement: (1) **EEVDF deadline math** — `kernel/sched.c::insert_sorted` orders the per-CPU run tree by `vd_t`, so the next pick is always the deadline-tightest thread; v1.0 uses uniform weight=1, so `vd_t` is the time the slice was granted (`grant_slice`), and a slice is charged for all its thread runs across sleeps (`charge`): the model assumes a fair choice among runnable threads, and this is what makes it fair (S29-482). (2) **Timer-driven preempt** — `arch/arm64/timer.c::timer_irq_handler` → `kernel/sched.c::sched_tick` charges `slice_remaining` and sets `g_need_resched[cpu]` when the slice is over; `arch/arm64/exception.c` IRQ-return path calls `preempt_check_irq` → `sched()` to honor the flag. It ends a slice; it does not bound a wait, which a higher band, a syscall body that runs on, or a sleeper with an older key can lengthen (I-17 is a target). (3) **WFI loop in idle CPUs** — `kernel/sched.c::per_cpu_main` re-enters `sched()` on every IPI_RESCHED, so a runnable thread on a peer's runq triggers steal-and-dispatch on the next idle wake. The spec's SF-on-Resume + SF-on-Yield + SF-on-WakeAll abstracts this layered impl-side enforcement to "fire if enabled inf often." |

### P4-Ic6-impl landed (this chunk; R12-sched kernel-side resolution)

- **`g_bootcpu_idle`** — a dedicated boot-CPU idle Thread allocated in `boot_main` via `thread_create(kproc(), bootcpu_idle_main)`, registered via `sched_set_bootcpu_idle()`. **Off-tree** by design: NOT `ready()`'d into BAND_IDLE's run tree. Used solely as the deadlock-path fallback in `sched()` when prev is SLEEPING/EXITING and no peer is runnable system-wide.
- **`bootcpu_idle_main()`** — runs the WFI idle loop body symmetric to `kernel/smp.c::per_cpu_main`'s tail loop on secondaries (IRQ-mask + idle_in_wfi flag + sched + wfi + clear-flag).
- **`sched_set_bootcpu_idle()`** — set-once registration with magic + band validation. Stored in static `g_bootcpu_idle` in sched.c (read-only after init).
- **`sched()` deadlock path** — replaces `extinction("sched: deadlock — current is blocking, no runnable peer system-wide")` with: when `prev->state != THREAD_RUNNING` AND pick_next + try_steal both NULL AND `smp_cpu_idx_self() == 0` AND `g_bootcpu_idle != NULL`, set `next = g_bootcpu_idle`. Defensive extinction kept for secondaries (their per_cpu_main idle is in BAND_IDLE's tree after first yield; the path is unreachable in practice).
- **Why off-tree?** preempt_check_irq runs at SpSel=1 (hardware-set on exception entry). If bootcpu_idle were in BAND_IDLE's tree, preempt's `pick_next` would switch to it via `cpu_switch_context`, which does `mov sp, x9` — at SpSel=1 this writes to SP_EL1 (the per-CPU exception stack pointer), clobbering it with bootcpu_idle's kstack address. By restricting bootcpu_idle to the deadlock path (which fires only from VOLUNTARY sched() callers at SpSel=0), `cpu_switch_context`'s SP write naturally targets SP_EL0, and the per-CPU exception stack stays intact.
- **`on_cpu` protocol unchanged** — Direction B reuses the existing P2-Cf wakeup discipline. The wakeup() spin on `t->on_cpu` works correctly because the deadlock-path switch is a normal `cpu_switch_context(prev, g_bootcpu_idle)` at SpSel=0; prev's on_cpu is cleared via the standard `prev_to_clear_on_cpu` handoff in the resume path. No new sub-states (no THREAD_HALTED); no new cross-CPU rules.
- **Plan 9 heritage alignment** — bootcpu_idle is the Thylacine analog of Plan 9's per-CPU `runproc()` idle path. Plan 9 has no notion of "deadlock — current is blocking, no runnable peer system-wide" because `runproc()` calls `idlehands()` (architecture-specific WFI/HLT) when the runq is empty, treating idle as the natural empty-runq state rather than an error. This chunk brings Thylacine's boot CPU to the same model (post-impl, the boot CPU's "no work" state is bootcpu_idle's WFI loop, not extinction).
- **Test conversion**: `kernel/test/test_virtio_blk_probe.c` yield-poll loop replaced with `wait_pid`. The R12-sched workaround (kthread busy-yielding to keep itself RUNNABLE while child slept on hardware IRQ) is no longer needed — kthread now sleeps on the child_done rendez; deadlock-path switches to bootcpu_idle; IRQ wakes child; child exits; exit wakeup wakes kthread.
- **Closes R12-sched + R12-sched-impl deferred audits.** Trip hazards #181 (R12-sched original) + #185 (R12-sched-impl architectural choice) CLOSED.
- **Direction A (refactor on_cpu) explicitly NOT taken** — would have introduced a THREAD_HALTED sub-state with cross-CPU steal-skip rules. Direction B is architecturally cleaner (reuses existing mechanism), matches Plan 9 heritage, and Linux per-CPU swapper pattern.

### P4-Ic6-cfg landed (R12-wfi-cfg resolution)

- **`Wake(t)`** refined: now atomically clears `wfi[cpu]` of its chosen target. Models the impl invariant that an IRQ which places work into a wfi'd CPU's runq either (a) was delivered to that CPU directly — hardware lifts WFI when the IRQ becomes pending — or (b) was delivered to a peer CPU which then IPIs the target (P3-G's NotifyWFIPeer mechanism) and the IPI eventually delivers, clearing wfi[target]. Both impl paths produce identical post-state (RUNNABLE thread in runq[target] with ~wfi[target]); collapsing into a single atomic spec step is a sound abstraction for liveness. Without this refinement, the spec admitted a Wake-enqueues-into-wfi'd-runq deadlock with no corresponding impl trace.
- **`WakeAll`** refined: same wfi-clear pattern for cpu0 (the CHOOSE'd recipient of waiters), conditional on `waiters # {}` to avoid spurious-wake traces when WakeAll is a no-op.
- **`scheduler_liveness_wfi.cfg`** reparameterized from 2T × 2C → 1T × 2C. At 2T × 2C the cfg has been violating LatencyBound since the P3-G commit at `7a61651` (verified by TLC replay at that commit) due to a CHOOSE-determinism artifact: t1 alternates RUNNING/SLEEPING via Block/Wake while t2 gets Steal'd between c1 and c2 indefinitely, never picked by Resume (which always sees t1 in its target runq instead). The artifact is the same one documented in scheduler_liveness.cfg's comment (the spec lacks per-thread Resume fairness; the deferred Phase 5+ fix is `Resume(cpu, t)` parameterization with `SF_vars(Resume(cpu, t))` per (cpu, t) pair, bundled with EEVDF weight math). At 1T × 2C the runq is always a singleton or empty, so CHOOSE has no degree of freedom and the artifact disappears. The cfg's original F77/F78 intent (verify NotifyWFIPeer fairness prevents WFI starvation) was not actually being exercised at 2T × 2C — the lasso never reached the F77/F78 scenario shape. The buggy companion (`scheduler_buggy_wfi.cfg`, still 2T × 2C) verifies F77/F78 negatively (drops WFI fairness; produces stuttering counterexample). The 1T × 2C reparameterization preserves the WFI dynamics check (EnterWFI / NotifyWFIPeer / IPI_Deliver fairness; Wake's wfi-clear) while eliminating the artifact.
- **R12-wfi-cfg deferred audit CLOSED**: previously tracked as "cfg parameters too tight" but the root cause turned out to be the spec-modeling gap in Wake/WakeAll (work could land in wfi'd runqs with no escape mechanism) AND the pre-existing CHOOSE-determinism artifact at 2T × 2C. Both addressed.
- **State count effects**: `scheduler.cfg` distinct states 25416 → 15840 (Fix A constrains Wake/WakeAll's post-state — fewer reachable states). `scheduler_buggy_wfi.cfg` 5760 → 3888 (same effect through Wake/WakeAll's tighter semantics). Other cfgs unchanged (no Wake/WakeAll fires under their action restrictions).

### P4-Ic6-spec landed (R12-sched fairness extension)

- **`HardwareWakeProgress`** temporal property added: `\A t : [](state[t] = "SLEEPING" /\ t \notin waiters => <>(state[t] # "SLEEPING"))`. Captures the spec-level invariant that every non-cond-waiter SLEEPING thread (i.e., a thread blocked on a hardware-IRQ Rendez in the impl) must eventually leave SLEEPING. The exclusion `t \notin waiters` matches `Wake(t)`'s precondition: cond-waiters are woken by `WakeAll`, not `Wake`, so they fall outside this property's scope. **Distinct from `LatencyBound`**: LatencyBound is a RUNNABLE-only property and vacuously holds when threads stay SLEEPING. HardwareWakeProgress is the property that *fails* when hardware-blocked threads starve — exactly what R12-sched is about.
- **`Liveness_Hwake`**: `Liveness_Wfi /\ \A t : SF_vars(Wake(t))`. SF on Wake encodes "hardware IRQs eventually deliver" — the external-event guarantee independent of any kernel scheduling decision.
- **`Spec_Live_Hwake == Init /\ [][Next]_vars /\ Liveness_Hwake`**.
- **`scheduler_liveness_hwake.cfg`** (2T × 1C, MaxIPIs=2): correct, 23 distinct states, Invariants + LatencyBound + HardwareWakeProgress all hold.
- **`scheduler_buggy_hwake.cfg`** (2T × 1C, MaxIPIs=2): SPECIFICATION uses `Spec_Live` (no SF on Wake). HardwareWakeProgress violated at depth 4 — two consecutive Block(c1) actions leave both threads in SLEEPING, then state stutters indefinitely. Models the R12-sched impl bug (`kernel/sched.c::sched()` extincts on "no runnable peer system-wide" before hardware can deliver an IRQ-driven wakeup).
- **`Wake(t)`** semantic now documented in spec header comments as the abstract model of `kernel/irqfwd.c::kobj_irq_dispatch` → `kernel/sched.c::wakeup()` for a thread blocked on a hardware-IRQ Rendez. The spec models only one shared `cond` while the impl has many Rendez; threads blocked on a hardware Rendez are NOT in the spec's `waiters` set (which the spec reserves for cond-waiters), so Wake(t)'s precondition `t \notin waiters` is exactly the abstraction boundary that matches "hardware-blocked thread".
- **~~Impl mapping deferred~~** — CLOSED at P4-Ic6-impl via Direction B. See P4-Ic6-impl landed section above. Direction A (refactor on_cpu) NOT taken; Direction B (separate boot-CPU idle thread) chosen for Plan 9 heritage alignment + minimal mechanism reuse.
- **Pre-existing finding (CLOSED at P4-Ic6-cfg)**: `scheduler_liveness_wfi.cfg` (P3-G) had been violating LatencyBound since the P3-G commit at `7a61651`. Initially diagnosed as "cfg parameters too tight" during P4-Ic6-spec; deeper investigation at P4-Ic6-cfg revealed two distinct issues: (1) a real spec-modeling gap where Wake/WakeAll could place work into a wfi'd CPU's runq with no escape mechanism (closed by the Wake-clears-wfi + WakeAll-clears-wfi refinement landed at P4-Ic6-cfg); (2) a pre-existing CHOOSE-determinism artifact at 2T × 2C unrelated to WFI (resolved by reparameterizing the cfg to 1T × 2C, matching scheduler_liveness.cfg's same workaround for the same artifact). See P4-Ic6-cfg landed section above for the resolution detail.

### P3-G landed

- **`wfi: [CPUs -> BOOLEAN]`** variable added: TRUE while CPU is halted in WFI awaiting IPI. Maps to `kernel/sched.c::struct CpuSched::idle_in_wfi`.
- **`EnterWFI(cpu)`** action: pre `current[cpu]=NULL ∧ runq[cpu]={} ∧ ~wfi[cpu] ∧ Cardinality(CPUs)>1`. Effect: `wfi[cpu]=TRUE`. Maps to `kernel/smp.c::per_cpu_main`'s set-and-WFI sequence in the idle loop.
- **`NotifyWFIPeer(src, dst)`** action: pre `wfi[dst] ∧ ∃c: runq[c]≠{} ∧ ¬TakesItself(c)` (2026-12-31, S29-831: no peer is told of the one thread of an awake CPU that runs none; `kernel/sched.c::cpu_rests`). In `scheduler_liveness_wfi.cfg`, with one thread, it is never enabled since then; `scheduler_liveness_busy.cfg` (2T × 2C, the waking CPU busy for good) is the clean run that needs it, and `scheduler_buggy_busy.cfg`, where nobody is told, violates LatencyBound. Sends IPI; structurally identical to `IPI_Send` with stronger precondition. Maps to `kernel/sched.c::sched_notify_idle_peer` called from `ready()`.
- **`Resume(cpu)`** + **`Steal(stealer, victim)`** preconditions extended with `~wfi`. The impl-side analogue: a CPU in WFI is halted; can't run `sched()` and can't `try_steal` until IPI wakes it.
- **`IPI_Deliver(src, dst)`** + **`BuggyIPI_Deliver`**: also clear `wfi[dst]=FALSE`. Models the GIC SGI delivery exiting WFI on the dst CPU.
- **`Liveness_Wfi`**: extends `Liveness` with `\A pair : SF_vars(NotifyWFIPeer(pair[1],pair[2])) ∧ \A pair : SF_vars(IPI_Deliver(pair[1],pair[2]))`. Strong fairness on both clauses ensures a WFI'd CPU never indefinitely starves a runnable thread.
- **`Spec_Live_Wfi == Init ∧ [][Next] ∧ Liveness_Wfi`**.
- **`scheduler_liveness_wfi.cfg`** (1T × 2C since P4-Ic6-cfg; was 2T × 2C 2026-05-11 and earlier, reparameterized to avoid CHOOSE-determinism artifact — see P4-Ic6-cfg section above), MaxIPIs=2: correct, 1008 distinct states, LatencyBound holds.
- **`scheduler_buggy_wfi.cfg`** (2T × 2C, MaxIPIs=2): SPECIFICATION uses `Spec_Live` (no WFI fairness). LatencyBound violated — TLC produces counterexample showing CPU stuck in WFI while a thread starves on a peer's runq. Models the F78 impl bug (ready/wakeup don't IPI a WFI'd peer). State count 3888 distinct (was 5760 pre-P4-Ic6-cfg; Wake/WakeAll Fix A constrains some Wake post-states).
- Existing `scheduler.cfg` state count grew 10188 → 25416 due to the wfi variable. All existing buggy configs (`scheduler_buggy.cfg` / `_steal.cfg` / `_ipi.cfg` / `_starve.cfg`) still produce their original counterexamples; the wfi addition is orthogonal.
- Closes R5-H **F77** (try_steal contention sentinel + sched retry; impl-only, no spec change required) + **F78** (WFI machinery + NotifyWFIPeer fairness).
- ARCH §28 **I-9** (NoMissedWakeup) and **I-18** (IPIOrdering) preserved by the extension. **I-17** (LatencyBound) proven across two universes: 1C cooperative-only (`scheduler_liveness.cfg`, 23 states) AND 1T × 2C with WFI/IPI (`scheduler_liveness_wfi.cfg`, 1008 states; reparameterized at P4-Ic6-cfg — see that section).

### P2-H landed (prior)

- `LatencyBound` temporal property (`\A t : [](state[t] = "RUNNABLE" => <>(state[t] = "RUNNING"))`).
- `Liveness == /\ \A cpu : SF_vars(Resume(cpu)) /\ \A cpu : SF_vars(Yield(cpu)) /\ SF_vars(WakeAll)`.
- `Spec_Live == Init /\ [][Next]_vars /\ Liveness`.
- `Steal` precondition tightened: `current[stealer] = NULL` added — only an idle CPU steals (matches impl: `try_steal` is called from `pick_next` inside `sched()`, when calling CPU is between releasing prev and picking next). Closes a spurious steal-back-and-forth lasso. Safety state-space numbers shifted slightly post-refinement.
- `scheduler_liveness.cfg` (2T × 1C, MaxIPIs=1): `Spec_Live` + invariants + `LatencyBound` clean at 23 distinct states. Liveness check at minimal universe deliberately — full-universe per-thread fairness requires `Yield(cpu, t)` parameterization (see deferred section in scheduler.tla).
- `scheduler_buggy_starve.cfg` (2T × 1C): `Spec` (no fairness) + `LatencyBound` produces stuttering counterexample at depth 3. Documents "without fairness, the scheduler does not satisfy I-17."
- ARCH §28 I-17 promoted from "in spec" to **"proven in spec at minimal universe + counterexample documented"**. Full-universe refinement deferred to Phase 5+ when sched_setweight introduces meaningful weight asymmetry.

### P2-Cg landed

- `Steal(stealer, victim)` action (~10 lines TLA+): models cross-CPU work-stealing as atomic transfer. Maps to `kernel/sched.c::try_steal` (line 273). The thread keeps its key and its slice; the spec models neither (`sched_slice.tla` does).
- `BuggySteal(stealer, victim)` action: models forgotten unlink → thread in two runqs. Counterexample in `scheduler_buggy_steal.cfg` at depth 4.
- `IPI_Send(src, dst)` + `IPI_Deliver(src, dst)` actions: per-pair FIFO queue with monotonic seq numbers. Maps to `arch/arm64/gic.c::gic_send_ipi` + `kernel/smp.c::ipi_resched_handler`.
- `BuggyIPI_Deliver(src, dst)` action: pops arbitrary index, advances deliver_seq. Counterexample in `scheduler_buggy_ipi.cfg` at depth 6.
- `NoDoubleEnqueue` invariant: thread in at most one runq.
- `IPIOrdering` invariant: head of any non-empty queue equals next-expected delivery seq.
- `MaxIPIs` constant bounds state space (queue length AND total sends per pair). At MaxIPIs=2 with 3 threads + 2 CPUs, scheduler.cfg explores 10188 distinct states in <1 s.

### P2-Bc landed (preempt mapping; carried from prior chunk)

- Timer-IRQ-driven preemption path mapped to spec's existing Yield action — non-deterministic Yield in the spec covers both cooperative and involuntary yields. NoMissedWakeup atomicity preserved by sleep()'s spin_lock_irqsave bracketing.
- Per-thread slice + replenish-on-RUNNING modeled implicitly: the spec's Yield can fire at any state, which corresponds to "preempt-when-slice-expires" being an arbitrary scheduler decision.

### Deferred (post-P2-H)

- **Full-universe LatencyBound** with per-thread fairness: requires parameterizing Yield/Block by both `(cpu, thread)` and adding SF for each pair. State space + fairness-clause cardinality both grow; meaningful when EEVDF weights differ (since equal-weight round-robin emerges naturally from CHOOSE rotation at minimal universe). Phase 5+ when `sched_setweight` is exposed.
- **Quantitative LatencyBound** (slice × N step bound): requires explicit `Slice` variable + step counter. Today's qualitative ("eventually") form is what TLA+ liveness checks naturally; quantitative bounds need a refinement mapping. Defer to whenever a numeric bound at the spec level becomes load-bearing (e.g., real-time scheduler work post-v1.0).
- **Full EEVDF math**: `vd_t = ve_t + slice × W_total / w_self` with weighted virtual time advance. Becomes meaningful when weights differ — Phase 5+ when sched_setweight is exposed. v1.0 weight=1 always; the key is the time the slice was granted, which sorts as the full form does at one weight and one slice length (`sched_slice.tla`).
- **`PickIsMinDeadline` invariant**: implies the impl's pick-min-vd_t is correct. Currently provable manually (the impl is mechanically pick-min) but not modeled.
- **Per-IPI-type ordering**: when multiple IPI types coexist (P5+ TLB shootdown, halt, generic), the ordering invariant should refine to per-(src, type, dst) FIFO. Today's per-(src, dst) version is sound only when all IPIs are equal-priority + same-type.
- **`finish_task_switch` ordering invariant**: P2-Ce `pending_release_lock` handoff + P2-Cf `prev_to_clear_on_cpu` handoff maintain "destination CPU completes prev's release before resuming." The spec's atomic-action model already enforces this implicitly; an explicit invariant would require modeling intermediate save states.
- **`Spawn(t)` action**: open-universe thread creation (current spec is closed-universe). P2-D rfork lands the impl side; spec extension follows.

---

## sched_slice.tla — what a slice costs (S29-482, I-8 within a band)

`specs/check-sched-slice.sh` checks its four cfgs.

| Spec | Impl | Notes |
|---|---|---|
| `Grant(t)` | `kernel/sched.c::grant_slice` | The key (`vd_t`, the time) and the slice, together; the one place that sets either |
| the charge in `Sleep`, `Tick` | `kernel/sched.c::charge` | At every switch-out, before the pick, and at every tick |
| `Dispatch`, `First` | `pick_next` over `insert_sorted` | The oldest grant first |
| `Sleep(t)`'s grant | `sched()`'s block path, `sched_slice_spent` | A used slice is granted anew at the sleep |
| `Wake(t)` | `wake_rendez_waiter` -> `ready_on` | The key and the slice stay; a thread of the same band that is running goes on to the end of its own |
| `Tick(t)`'s end | `sched_tick` -> `preempt_check_irq` -> `sched()` | The yield path grants |
| `Born(t)` | `ready_on`, `nsched == 0` | A new thread joins behind those that wait |

---

## territory.tla — P2-Ea spec + P5-attach-mount extension (impl at P2-Eb + P5-attach-mount)

> **Currency note (RW-10, 2026-06-11).** The Mount/Unmount rows below model a
> PATH-keyed mount table; **stalk-2 re-keyed `PgrpMount` to the full
> mount-point Spoor identity `(dc, devno, qid.path)`** (`kernel/territory.c`
> mount/unmount/mount_lookup; STALK-DESIGN §5 + ARCH §9.6.7), and the impl
> additionally carries a mount-graph cycle check (`territory.c:587`) the spec
> does not model (the spec's `NoCycle` covers the bind graph only). The
> refcount-consistency invariant the spec pins is key-shape-independent and
> still holds as mapped; the re-key + the second cycle check are unmodeled
> strengthenings, not violations. RW-4 added the per-Territory `ns_lock`
> (SA-F1) — also unmodeled (the spec's actions are atomic).

Status: **cycle-freedom proven; isolation structural; mount-refcount consistency proven; impl landed at P2-Eb + P5-attach-mount.** Models the Plan 9 territory primitives — `bind` as a directed graph with cycle-freedom (I-3) the primary state invariant, AND `mount` as a (path, Spoor) graft table with `MountRefcountConsistency` the per-Spoor refcount invariant per ARCH §9.6.6. Isolation (I-1) is structural. RFNAMEG (shared territory) is deliberately not modeled at this phase. The user-visible `mount` syscall is deferred until fd-syscall infrastructure exists (P5-fd-syscalls); the kernel-internal C API is the v1.0 deliverable.

TLC verdicts at `Procs = {p1, p2}, Paths = {a, b, c}, Spoors = {s1, s2}`:

| Config | Flag | Verdict | Depth | Distinct states |
|---|---|---|---|---|
| `territory.cfg`                         | (all FALSE)                       | clean (no error)              | full  | 2,560,000 |
| `territory_buggy.cfg`                   | `BUGGY_CYCLE = TRUE`              | NoCycle violated              | 4     | 106 |
| `territory_buggy_mount_no_refbump.cfg`  | `BUGGY_MOUNT_NO_REFBUMP = TRUE`   | MountRefcountConsistency violated | 2 | 172 |
| `territory_buggy_unmount_no_refdrop.cfg`| `BUGGY_UNMOUNT_NO_REFDROP = TRUE` | MountRefcountConsistency violated | 3 | 884 |
| `territory_buggy_destroy_leak.cfg`      | `BUGGY_DESTROY_LEAK = TRUE`       | MountRefcountConsistency violated | 3 | 855 |

| Spec action | Source location | Notes |
|---|---|---|
| `Init` | `kernel/territory.c::territory_init` (P2-Eb) | Empty bindings + empty mounts per Proc; refcount = 0 per Spoor. |
| `Bind(p, src, dst)` | `kernel/territory.c::bind` (P2-Eb) | The cycle-checked bind primitive. Verify-then-insert. |
| `Unbind(p, src, dst)` | `kernel/territory.c::unbind` (P5-attach-mount; renamed from `unmount`) | Removes a bind edge. The verb `unmount` was repurposed at P5-attach-mount for the mount-table primitive; this function is the bind-edge remover. |
| `Mount(p, s, path)` | `kernel/territory.c::mount` (P5-attach-mount) | Idempotent on `(target, source)` equality; bumps `spoor_ref(source)` per new entry. MREPL replaces an existing entry at the same target. |
| `Unmount(p, s, path)` | `kernel/territory.c::unmount` (P5-attach-mount) | Removes ONE entry per call; drops `spoor_unref(source)`. The impl looks up by `target_path` (first match); the spec quantifies over `s` because at the spec level the entry is a `(path, s)` pair. |
| `ForkClone(parent, child)` | `kernel/territory.c::territory_clone` (called by `kernel/proc.c::rfork`) | Deep-copies bindings AND mounts; for each cloned mount entry, calls `spoor_ref(source)`. Precondition (spec): child's territory must be in Init state — mirrors the impl's "alloc-then-clone" sequence. |
| `DropRoot(p)` | `kernel/territory.c::territory_drop_root`, from `proc_confine` (`kernel/proc.c`) on a child nobody can reach yet | The root and every mount go, covered members included, with one reference each. `shed_unmarked_locked` with nothing marked. |
| `BuggyDropKeepsMounts(p)` | the same function without its shed | The root goes and the mounts stay, so a root the child makes later finds them again. `DropShedsAll`. Test: `spawn_root.no_path_resolves`. |
| `BuggyBind` / `BuggyMountNoRefbump` / `BuggyUnmountNoRefdrop` / `BuggyDestroyLeak` | (none — bug classes statically prevented by impl discipline) | Each clean action's refcount update is mechanical and inseparable from the table mutation; a caller that bypasses `mount()` / `unmount()` / `territory_clone()` / `territory_unref()` would re-introduce the bug. |

| Spec invariant | Source enforcement |
|---|---|
| `NoCycle` (no path is reachable from its own bindings via transitive closure) | `kernel/territory.c::bind`'s cycle-check before insert. |
| `MountRefcountConsistency` (per-Spoor refcount equals cardinality of mount entries referencing it across all Territories) | spoor_ref / spoor_unref discipline at every mount-table mutation site: `mount` bumps before insert; `unmount` drops after remove; `territory_clone` bumps per cloned entry; `territory_unref` final-release drops per remaining entry BEFORE `kmem_cache_free`. |
| `MountRefcountNonNegative` | `spoor_unref`'s underflow extinct guarantees the counter never drops below zero. |

### UM (union mounts) extension — spec-first re-enabled (2026-09-02)

> **Currency note (UM, 2026-09-02).** The Mount/Unmount rows above modeled an
> UNORDERED `mounts: [Procs -> SUBSET (Paths X Spoors)]` set. The union-mounts
> arc **upgraded `mounts` to an ordered `morder: [Procs -> [Paths -> Seq(Member)]]`**
> where `Member == [s: Spoors, mb: BOOLEAN, mc: BOOLEAN]` (mb = mounted MBEFORE,
> mc = MCREATE). One representation now, not a set beside a seq. The refcount +
> NoCycle invariants are preserved (adapted to occurrence-counting over the
> sequences); the config-table numbers above are the pre-UM bounds and are
> superseded by the table below.

Models the Plan 9 union semantics ARCH §9.5/§9.6 declares but the v1.0 walk never
grew (`docs/reference/18-territory.md` had them "Phase 5+"): a union point's members
are the GRAFTED sources in declared order (MBEFORE prepended = searched first,
MAFTER appended = last, MREPL = replace the whole group); the mounted-on dir's own
contents are NOT an implicit member (grafted-sources-only — this also sidesteps the
`would_create_mount_cycle` self-mount check, so no original-as-member case). New
`holds: [Spoors -> SUBSET Names]` (member contents, fixed at Init, explored for
coverage) drives the five new union invariants:

- `OrderCorrect` — every MBEFORE member precedes every MAFTER member in a point's
  sequence (search order). `BuggyMountOrder` appends an MBEFORE member -> violated.
- `WalkFirstHit` — walk `pt/nm` lands on the EARLIEST member holding `nm`
  (`WalkSel = FirstHolder`). `BUGGY_WALK_LAST_HIT` returns the last holder.
- `ReaddirDedupFirstWins` — the union listing is complete, deduplicated by name,
  first-member-wins. `BUGGY_READDIR_LAST_WINS` keeps the last holder.
- `CreateTargetCorrect` — a create lands in the first MCREATE member (or nowhere).
  `BUGGY_CREATE_ANY_MEMBER` ignores MCREATE (picks the first member).
- `RemoveTargetCorrect` (UM-7 F3) — a remove (unlink / rmdir / rename source)
  acts on the first member HOLDING the leaf (`RemoveSel = FirstHolder`, the same
  first-hit as walk), never the MCREATE member. `BUGGY_REMOVE_MCREATE_MEMBER`
  routes remove through the create target -> violated whenever the holder is not
  the first MCREATE member (the F3 mis-selection).

TLC verdicts at `Procs = {p1, p2}, Paths = {a, b}, Spoors = {s1, s2}, Names = {n1}`
(+ `CONSTRAINT StateConstraint`, non-empty points <= 2):

| Config | Flag | Verdict | Distinct |
|---|---|---|---|
| `territory.cfg`                          | (all FALSE)                | clean (no error), diameter 9 | 2,032,452 |
| `territory_buggy.cfg`                     | `BUGGY_CYCLE`              | NoCycle violated                  | (fast) |
| `territory_buggy_mount_no_refbump.cfg`    | `BUGGY_MOUNT_NO_REFBUMP`  | MountRefcountConsistency violated | (fast) |
| `territory_buggy_unmount_no_refdrop.cfg`  | `BUGGY_UNMOUNT_NO_REFDROP`| MountRefcountConsistency violated | (fast) |
| `territory_buggy_destroy_leak.cfg`        | `BUGGY_DESTROY_LEAK`      | MountRefcountConsistency violated | (fast) |
| `territory_buggy_chroot_no_refbump.cfg`   | `BUGGY_CHROOT_NO_REFBUMP` | MountRefcountConsistency violated | (fast) |
| `territory_buggy_mount_order.cfg`         | `BUGGY_MOUNT_ORDER`       | OrderCorrect violated             | (fast) |
| `territory_buggy_walk_last_hit.cfg`       | `BUGGY_WALK_LAST_HIT`     | WalkFirstHit violated             | (fast) |
| `territory_buggy_readdir_last_wins.cfg`   | `BUGGY_READDIR_LAST_WINS` | ReaddirDedupFirstWins violated    | (fast) |
| `territory_buggy_create_any_member.cfg`   | `BUGGY_CREATE_ANY_MEMBER` | CreateTargetCorrect violated      | (fast) |
| `territory_buggy_remove_mcreate.cfg`      | `BUGGY_REMOVE_MCREATE_MEMBER` | RemoveTargetCorrect violated  | (fast) |

**Rule-pin note (UM-7 R2-F8).** The union selectors (`WalkSel` / `CreateSel` /
`RemoveSel`) are DEFINITIONAL invariants -- each states the SELECTION RULE
(`= FirstHolder` / `= FirstCreateMember`) and its buggy cfg discriminates that
rule. No `Next` action consumes them, so the model pins WHICH member an op
picks, not the two-step IMPL mechanism (e.g. the R2-F4 uncrossed-point ->
caller-re-probe path, fixed by probing member index 0). Treat these as rule
pins, not mechanism models; the mechanism's rigor is the audit + the runtime
tests.

Each of the union buggy cfgs was ALSO checked against ONLY its target
invariant (not the `Invariants` bundle) and violates exactly that one — the
discrimination control (a bug hits its own check, not incidentally a refcount one).

Impl mapping (lands at UM-3/UM-4/UM-5): `MountBefore`/`MountAfter`/`MountRepl` ->
`kernel/territory.c::mount` (MBEFORE insert-at-group-front / MAFTER append / MREPL
replace-whole-group); `Unmount` -> `::unmount` (shift-down, order-preserving);
`morder` iteration -> new `::mount_members` (ordered ref-held sources); `WalkSel` /
`ReaddirSel` / `CreateSel` -> `kernel/stalk.c` union walk + the union readdir merge;
`RemoveSel` -> `kernel/stalk.c::stalk_union_member_holding` (UM-8c, the F3 remove
member-selection) via the `STALK_REMOVE` amode + `syscall.c::viv_union_member`.

### B-1d-u: the covered directory (Plan 9 unions, 2026-09-25)

> **Currency note (B-1d-u, 2026-09-25).** The UM paragraph above says the
> mounted-on directory's own contents are NOT an implicit member
> ("grafted-sources-only"). Superseded by the operator's vote for Plan 9
> unions (vault `dec-2026-09-24-union-covered-directory`): an MBEFORE / MAFTER
> mount at a directory point hosting no member makes the covered directory a
> member, as Plan 9's cmount adds the old node. The UM table above is the
> pre-B-1d-u run; the table below supersedes it.

Model additions: `CovDirs` (each Path's own directory, disjoint from `Spoors`,
so every Spoor pairing of the UM model is still explored) and the fixed
injection `Covered`; `Member.cv`; `FilePaths` (the points that are not
directories); `COV_MOUNTABLE` (a covered directory may also be mounted at
another point); the history variable `unioned` (a group a fresh ordered mount
started that nothing has since replaced or emptied -- it tells a union that
lost its covered member from an MREPL group that never had one); the UM-8 F6
`Reposition` action, modelled for the first time (freshness is judged before
the move removes the member); `SYMMETRY Symm` over Procs and Spoors on the two
large clean cfgs (the soundness argument is the comment at `Symm`).

Seven invariants, each failed by its own buggy cfg:

- `UnionHasCovered` -- a union a fresh MBEFORE / MAFTER started keeps its
  covered member. `BUGGY_UNION_NO_COVERED` (the pre-vote union).
- `CoveredOnlyInUnion` -- nothing else grows one. `BUGGY_FRESH_AFTER_REMOVE`
  (a reposition judges freshness after removing the member).
- `CoveredIsItsPoint` -- at most one, the point's own directory, never MBEFORE
  or MCREATE. `BUGGY_COVERED_TAKES_FLAGS` (added at holotype round 3's close,
  vault `fnd-b1d-r3-s3`: until then no cfg failed it).
- `CoveredPlacement` -- MBEFORE members ahead of it, MAFTER members behind.
  `BUGGY_COVERED_LAST` (a fresh MAFTER puts the new tree first).
- `NoOrphanCovered` -- it leaves with the last mounted member.
  `BUGGY_UNMOUNT_ORPHANS_COVERED`.
- `NoSelfMount` (I-3) -- a point's own directory is never mounted at it as an
  ordinary member. `BUGGY_SELF_MOUNT`.
- `NoCoveredFile` -- a file point never grows one. `BUGGY_COVER_FILE`.

TLC at `Procs = {p1, p2}, Paths = {a, b}, Spoors = {s1, s2}, CovDirs = {ca,
cb}, Names = {n1}` (+ `CONSTRAINT StateConstraint`); every cfg lists every
invariant, so a buggy cfg is judged against the whole set, not only its target.
Run 2026-09-25 on thyla-keep (TLC 2026.09.17 rev 142d0ba, OpenJDK 21, 32 aarch64 cores):

| Config | Constants | Verdict | Distinct |
|---|---|---|---|
| `territory.cfg` | all flags FALSE, `Symm` | clean, depth 11 | 8,052,876 |
| `territory_file_point.cfg` | `FilePaths = {b}`, `Symm` | clean, depth 11 | 1,372,428 (4,380,876 before the 2026-09-25 Emount refusal) |
| `territory_cov_alias.cfg` | `COV_MOUNTABLE`, `Procs = {p1}`, `Spoors = {s1}` | clean, depth 9 | 202,800 |
| `territory_buggy.cfg` | `BUGGY_CYCLE` | `NoCycle` violated | (fast) |
| `territory_buggy_mount_no_refbump.cfg` | `BUGGY_MOUNT_NO_REFBUMP` | `MountRefcountConsistency` violated | (fast) |
| `territory_buggy_unmount_no_refdrop.cfg` | `BUGGY_UNMOUNT_NO_REFDROP` | `MountRefcountConsistency` violated | (fast) |
| `territory_buggy_destroy_leak.cfg` | `BUGGY_DESTROY_LEAK` | `MountRefcountConsistency` violated | (fast) |
| `territory_buggy_chroot_no_refbump.cfg` | `BUGGY_CHROOT_NO_REFBUMP` | `MountRefcountConsistency` violated | (fast) |
| `territory_buggy_mount_order.cfg` | `BUGGY_MOUNT_ORDER` | `OrderCorrect` violated | (fast) |
| `territory_buggy_walk_last_hit.cfg` | `BUGGY_WALK_LAST_HIT` | `WalkFirstHit` violated | (fast) |
| `territory_buggy_readdir_last_wins.cfg` | `BUGGY_READDIR_LAST_WINS` | `ReaddirDedupFirstWins` violated | (fast) |
| `territory_buggy_create_any_member.cfg` | `BUGGY_CREATE_ANY_MEMBER` | `CreateTargetCorrect` violated | (fast) |
| `territory_buggy_remove_mcreate.cfg` | `BUGGY_REMOVE_MCREATE_MEMBER` | `RemoveTargetCorrect` violated | (fast) |
| `territory_buggy_union_no_covered.cfg` | `BUGGY_UNION_NO_COVERED` | `UnionHasCovered` violated | (fast) |
| `territory_buggy_fresh_after_remove.cfg` | `BUGGY_FRESH_AFTER_REMOVE` | `CoveredOnlyInUnion` violated | (fast) |
| `territory_buggy_covered_takes_flags.cfg` | `BUGGY_COVERED_TAKES_FLAGS` | `CoveredIsItsPoint` violated | (fast) |
| `territory_buggy_covered_last.cfg` | `BUGGY_COVERED_LAST` | `CoveredPlacement` violated | (fast) |
| `territory_buggy_unmount_orphans_covered.cfg` | `BUGGY_UNMOUNT_ORPHANS_COVERED` | `NoOrphanCovered` violated | (fast) |
| `territory_buggy_self_mount.cfg` | `BUGGY_SELF_MOUNT` | `NoSelfMount` violated | (fast) |
| `territory_buggy_cover_file.cfg` | `BUGGY_COVER_FILE` | `NoCoveredFile` violated | (fast) |

`specs/check-territory.sh` runs all twenty, pins the three clean counts, and
asserts WHICH invariant each buggy cfg violates; the buggy cfgs run on one
worker, so the attribution is the model's and not a worker race's. The script
refuses a cfg it does not judge. Checked before use by a sabotaged copy that
dropped two clean cfgs, mis-pinned `cov_alias` by one state and named the
wrong invariant for `buggy_self_mount`: all three failed, by name. The two
large clean cfgs came out identical across two independent runs: first on
16 and 14 workers side by side, then under the script on 32, 8,052,876 and
4,380,876 both times.

Impl mapping: `CovAdded` / `Placed` -> `kernel/territory.c::mount`'s
`starts_union` (judged before the UM-8 reposition scan: an MBEFORE / MAFTER,
never MREPL or flagless, at a directory point hosting no member; `CovGuard` is
its QTDIR check, and `EmountOK`, which guards `MountBefore` / `MountAfter` /
`MountRepl`, is `kernel/syscall.c::sys_mount_for_proc`'s type check, Plan 9's
Emount, since the 2026-09-25 votes: every source in the model is a directory,
so no EL0 mount reaches a file point, and the kernel answers `-T_E_NOTDIR`)
and the two `mount_link` calls that place the covered entry, MCOVERED alone (`<new, covered>` for MBEFORE, `<covered, new>` for
MAFTER); `Reposition` -> the #219 / F6 reposition arm (the point is not fresh,
so no covered entry); `Unmount` -> `::unmount` (the covered entry is never
removed by name and leaves with the last mounted member); `NoSelfMount` ->
`would_create_mount_cycle` (the covered entry is the one self-edge, and only
`mount` builds it); a walk through a covered member -> `kernel/stalk.c::
stalk_cross_src` (clones it without crossing into its own mount; a mount chain
stops at a point whose member[0] is covered). Runtime: the 18 B-1d-u kernel
tests (`territory_mount.covered_*`, `union_keeps_covered`,
`no_covered_unless_fresh`, `territory.shed_covered_shares_fate`,
`stalk.union_covered_*`).

### B-1d-v: SYS_MOUNT's Emount (2026-09-25)

The two 2026-09-25 votes (vault `dec-2026-09-25-sys-mount-emount`, replaced by
`dec-2026-09-25-mrepl-only-at-a-file`) put Plan 9's `Emount` in
`sys_mount_for_proc`: a source whose type differs from the point's is refused
under any flag, and at a point that is not a directory only `MREPL` is
accepted. Every source in the model is a directory, so the half the model can
see is that no EL0 mount reaches a file point. A file mounted over a file with
`MREPL` sits beneath the model, and so does the flagless append the second vote
refuses, which needs two file members at one point; the kernel test
`sys_mount.refuses_all_but_mrepl_at_a_file` carries both.

Model changes. The file-point guard is split in two: `EmountOK(pt) ==
DirPoint(pt) \/ KERNEL_MOUNTS \/ BUGGY_EMOUNT` guards `MountBefore`,
`MountAfter` and `MountRepl` (the syscall's check), and `CovGuard(pt) ==
DirPoint(pt) \/ BUGGY_COVER_FILE` guards the covered member in `CovAdded`
(`starts_union`'s QTDIR conjunct). `KERNEL_MOUNTS` models `mount()`'s kernel
callers, which the syscall check does not cover. One invariant,
`NoMemberAtFile`: no file point holds a member (it does not bind the kernel's
callers). `territory_buggy_cover_file.cfg` now sets `KERNEL_MOUNTS`, since
without it no mount reaches a file point and `BUGGY_COVER_FILE` could not fail.

| Config | Constants | Verdict | Distinct |
|---|---|---|---|
| `territory_file_point_kernel.cfg` | `FilePaths = {b}`, `KERNEL_MOUNTS`, `Symm` | clean, depth 11 | 4,380,876 (the pre-refusal `file_point` count: with `KERNEL_MOUNTS` the mount actions are unguarded) |
| `territory_buggy_emount.cfg` | `FilePaths = {b}`, `BUGGY_EMOUNT` | `NoMemberAtFile` violated, depth 2 (one `MountBefore` at `b`) | (fast) |
| `territory_buggy_cover_file.cfg` | `FilePaths = {b}`, `BUGGY_COVER_FILE`, `KERNEL_MOUNTS` | `NoCoveredFile` violated, depth 2 | (fast) |

Run 2026-09-25 on thyla-keep (TLC 2026.09.17, OpenJDK 21, 32 aarch64 cores).
`specs/check-territory.sh` now runs all twenty-two and pins four clean counts:
`territory` 8,052,876, `territory_file_point` 1,372,428,
`territory_file_point_kernel` 4,380,876 and `territory_cov_alias` 202,800. Every
cfg came out as claimed, and each buggy cfg violated the invariant it names, on
one worker.

`SYMMETRY Symm` reduces three clean cfgs now: `territory`, `territory_file_point`
and `territory_file_point_kernel`. The buggy cfgs stay unreduced, so their
traces read directly; `territory_buggy_emount` lost the `SYMMETRY` line it had
been given (audit round 2). The whole set was re-run on 2026-09-28 (thyla-keep,
about 33 minutes): all twenty-two came out as claimed, the four clean counts
unchanged, and `territory_buggy_emount` violated `NoMemberAtFile` as claimed
with no reduction.

**A spawn with no root (2026-12-22, B-4).** `DropRoot` is `territory_drop_root`: the root and every
mount go, with their references. `territory_buggy_drop_keeps_mounts` lets the mounts stay and fails
`DropShedsAll`, which every cfg now lists. It is a property of the step and not of a state, because a
Territory that never had a root may hold mounts, so the script accepts "Action property X is violated"
beside "Invariant X is violated". Twenty-three cfgs. `DropRoot` reaches no state that an unmount
and a fresh Territory do not, so the clean counts should stay. *(pending: the whole set runs on
kora since 17:13Z; so far the new cfg fails as claimed and `territory_cov_alias` is clean with its
202,800 states.)*

**A person's own files in front of the system's (operator votes 2026-12-26 and 2026-12-29,
SYSTEM-DISK-DESIGN 7.6).** `MountOwn(p, pt)` is `kernel/territory.c::mount` with exactly
`MREPL|MCREATE` and the point's own directory as the source: the group becomes that directory
alone, as a member that takes creates. A later `MAFTER` (the system's directory) comes behind
it. Every other mount of a directory on itself is refused as before (`NoSelfMount`).
`UnmountOwn` is an unmount once the entry stands alone; while others are mounted beside it an
unmount takes one of them and the entry stays (`OwnStays`, a property of the step). `unioned`
says "no", "union" or "own", so `CoveredIsItsPoint` can ask for MCREATE exactly where the entry
was mounted for it. `OWN_MOUNTS` is FALSE in the cfgs of before, whose distinct-state counts
are therefore the same as they were, which is the check that nothing else moved.

| Config | Flags | Expected | Distinct states |
|---|---|---|---|
| `territory_own.cfg` | `OWN_MOUNTS`, `Procs = {p1}` | clean | 691,536 |
| `territory_own_fork.cfg` | `OWN_MOUNTS`, `Spoors = {s1}` | clean | 154,296 |
| `territory_buggy_own_lost.cfg` | `BUGGY_OWN_LOST` | `OwnStays` violated | (fast) |
| `territory_buggy_own_adds.cfg` | `BUGGY_OWN_ADDS` | `CoveredIsItsPoint` violated | (fast) |
| `territory_buggy_own_plain.cfg` | `BUGGY_OWN_PLAIN` | `CoveredIsItsPoint` violated | (fast) |
| `territory_buggy_own_file.cfg` | `BUGGY_OWN_FILE` | `NoCoveredFile` violated | (fast) |

**A union as the source, and the live mount graph (operator vote 247, 2026-12-31, ARCH 9.5).** Two things came
together. (1) The mount graph: its edges go from a point's own directory to each directory mounted there (`MStep`), every
mount asks `MountOK` before it (`would_create_mount_cycle`), and `NoMountCycle` says that no walk that crosses mounts comes
back to where it was. That closes `seam-mount-graph-unmodeled`; `NoCycle` ranges over the bind table, which production does
not have. The selections now answer with the directory a walk stands on (`Stand`) and no longer with the member, or a wrong
crossing could not be seen. (2) `MountUnion(p, q, pt, how, mc)` is `kernel/territory.c::mount` with a handle on what `q`
hosts: `UnionCopy` -> `mount_copy_flags` and `mount_put`, `Beside` -> what the point keeps, `sf` -> `MSELF`. `UnionGoesWhole` and
`UnionCreateIsTheCalls` are properties of the step. `UNION_MOUNTS` is FALSE in the cfgs of before. Their distinct-state counts are
the same as they were but for one: in `territory_cov_alias` a covered directory is mounted at another point, two such mounts
can lead to each other, and the live cycle check now refuses the second (202,800 before).

| Config | Flags | Expected | Distinct states |
|---|---|---|---|
| `territory_cov_alias.cfg` | as before | clean | 52,272 |
| `territory_union.cfg` | `UNION_MOUNTS`, `COV_MOUNTABLE`, `OWN_MOUNTS`, `Procs = {p1}`, `Spoors = {s1}` | clean | 78,400 |
| `territory_union_two.cfg` | `UNION_MOUNTS`, `Procs = {p1}` | clean | 1,524,188 |
| `territory_union_fork.cfg` | `UNION_MOUNTS`, `OWN_MOUNTS`, `Spoors = {s1}` | clean | 251,720 |
| `territory_union_again.cfg` | `UNION_MOUNTS`, `Procs = {p1}`, `Paths = {a, b, c}`, `Spoors = {s1}` | clean | 1,548,128 |
| `territory_buggy_mount_cycle.cfg` | `BUGGY_MOUNT_CYCLE` | `NoMountCycle` violated | (fast) |
| `territory_buggy_union_first_only.cfg` | `BUGGY_UNION_FIRST_ONLY`: the kernel before the vote | `UnionGoesWhole` violated | (fast) |
| `territory_buggy_union_reversed.cfg` | `BUGGY_UNION_REVERSED` | `UnionGoesWhole` violated | (fast) |
| `territory_buggy_union_covered_along.cfg` | `BUGGY_UNION_COVERED_ALONG` | `CoveredIsItsPoint` violated | (fast) |
| `territory_buggy_union_covered_crossed.cfg` | `BUGGY_UNION_COVERED_CROSSED` | `UnionGoesWhole` violated | (fast) |
| `territory_buggy_union_mark_lost.cfg` | `BUGGY_UNION_MARK_LOST` | `UnionGoesWhole` violated | (fast) |
| `territory_buggy_union_keeps_mcreate.cfg` | `BUGGY_UNION_KEEPS_MCREATE` | `UnionCreateIsTheCalls` violated | (fast) |
| `territory_buggy_union_cycle_first.cfg` | `BUGGY_UNION_CYCLE_FIRST` (without `NoSelfMount`, which is this rule's shortest case and was at times the one reported) | `NoMountCycle` violated | (fast) |

Run 2026-12-31 on GitHub's Linux runners, one job for each cfg (four workers for a clean one, one for a buggy one). Runtime:
`territory_mount.a_union_goes_whole`, `a_copy_of_a_copy`, `a_union_is_all_or_nothing`, `a_union_on_its_own_point`,
`a_marked_point`, `a_union_that_is_no_more`, `stalk.union_elsewhere*`. A birth with a union as its root is
`territory_shed.tla`'s (the union seed); that the child is confined besides is no mount and is not modeled.

Impl mapping: `EmountOK` -> `sys_mount_for_proc`'s check (`source_dir !=
point_dir || (!point_dir && !(flags & MREPL))`, `-T_E_NOTDIR`, the lookup's
reference released); `CovGuard` -> `starts_union`'s QTDIR conjunct in
`kernel/territory.c::mount`. Runtime: `sys_mount.refuses_a_type_mismatch`,
`refuses_all_but_mrepl_at_a_file`, `type_check_reads_only_qtdir` and
`accepts_an_ordered_mount_at_a_directory` at the syscall; the `mount()` layer's
`territory_mount.covered_file_point_stays_plain` for `KERNEL_MOUNTS`; on the
device, alloc-smoke's U-2f leg (a file over the `/srv` directory under every
placement, `/bin` over `/srv` through the three `bind_*` wrappers with the
placement read back from `/proc/<pid>/ns`, and `/bin/joey` over the
`/bin/system.key` file: refused without `MREPL`, and read back through the
key's name under it).

### P2-Ea landed (this chunk)

- `bindings` variable + Reachable transitive-closure helper.
- `Bind` / `BuggyBind` / `Unbind` / `ForkClone` actions.
- `NoCycle` invariant + `WouldCreateCycle` precondition helper.
- Two configs: territory.cfg (clean) + namespace_buggy.cfg (counterexample at depth 4).
- Isolation documented as structural (per-Proc function values; no shared mutable state at this phase).

### P2-Eb impl targets (next chunk)

- `kernel/include/thylacine/territory.h` — Territory struct (refcount + mount table).
- `kernel/territory.c` — `bind`, `unmount`, `territory_init`, `territory_clone`, lookup helpers.
- `struct Proc` extended with `struct Territory *territory`.
- `rfork` extended to call `territory_clone` for RFPROC (without RFNAMEG).
- Cycle-detection in `bind`: DFS over the existing bind graph.
- New tests: `territory.bind_smoke`, `territory.cycle_rejected`, `territory.fork_isolated`.

### Deferred

- **RFNAMEG (shared territory) at Phase 5+**: requires a separate Territory indirection layer in the spec (multiple Procs pointing at the same Territory). Isolation invariant becomes meaningful as a state predicate (Procs sharing a Territory see the same bindings; Procs with separate Territories don't). v1.0 P2-Eb extincts on RFNAMEG.
- **Walk determinism**: ARCH §9.1 lists "walk determinism" alongside cycle-freedom + isolation. The spec's binding graph is deterministic by construction (functional state); walk determinism is structurally satisfied. A separate state invariant could explicitly check "the lookup function is total + single-valued" — deferred.
- **Mount union semantics (MBEFORE / MAFTER / MREPL flags)**: the spec models `bindings[p][dst]` as a SET (no ordering). The impl's union-list ordering matters for lookup priority but doesn't affect cycle-freedom. Phase 5+ extension can refine this.
- **`mount` (9P-server-attaching variant)**: structurally identical to bind for the cycle-freedom + isolation invariants. Phase 4 (9P client) lands the impl.

## handles.tla — P2-Fa + P4-Ib + P4-Ic3 + P4-Ic5b1b spec (impl at P2-Fc + P4-Ib + P4-Ic3 + P4-Ic5b1b)

> **Currency note (RW-10, 2026-06-11).** Since this section was written:
> (a) **KOBJ_LOOM** landed as a FOURTH non-transferable partition
> (`handle.h:106-122` — anywhere below saying "three partitions"/"three
> asserts" is one short); (b) the **#844 handle-lifetime pass** rewrote the
> table internals (per-Proc table lock; `handle_get` returns a BY-VALUE
> snapshot with the obj refcount held, paired with `handle_put`) — the spec's
> abstract alloc/dup/transfer actions still map, but line numbers drifted;
> (c) no transfer codepath was ever built. Since 2026-12-22 (B-4) the model no
> longer has one over 9P either: a handle crosses at birth, or by **offer and
> claim** (I-4 as voted that day). The code for that is owed; the rows below say
> so. The connection, the end of an offer and who pays are `mycelium.tla`'s.

Status: **rights ceiling proven; hardware-handle non-transferability proven; no-handle-placed-by-a-call and offers-only-of-opted-in-devices proven; capability monotonicity proven; hw-handle non-duplicability proven; hw-resource exclusivity proven; hw-handle-implies-cap proven; rfork-capability-grant ceiling proven; elevation-only-cap axis + rfork-strip discipline proven (P5-hostowner); KObj_Srv non-transferability + walk-derivation proven (P5-corvus-srv); impl landed at P2-Fc + P4-Ib + P4-Ic3 + P4-Ic5b1b + P5-corvus-srv-impl-a1 (the `KObj_Srv` kind + its non-transferable partition; the `devsrv` walk-derivation lands in -impl-a3).** Models the kernel handle table with typed kobjs partitioned into transferable + hardware sets, per-handle provenance tags, waiting offers, per-Proc coarse capabilities, and dynamic per-Proc capability ceilings (rfork-time inheritance). ARCH §28 invariants pinned: I-2 (capability monotonic reduction), I-4 (birth, or offer and claim), I-5 (hardware handles non-transferable — covers MMIO + IRQ + DMA), I-6 (rights monotonic on transfer). I-7 (BURROW refcount + mapping lifecycle) is OUT OF SCOPE — covered by `burrow.tla`.

P4-Ic5b1b adds no new spec state, actions, or invariants — the existing `HwKObjs` partition + the 5 hw-kobj invariants (HwHandlesAtOrigin, NoHwDup, HwResourceExclusive, HwHandleImpliesCap, RightsCeiling) apply uniformly to KObj_DMA. PA stability is a structural impl property (no kernel code path mutates KObj_DMA's `pa` after `kobj_dma_create`). The kernel-allocates-PA discipline (vs MMIO's user-specifies-PA) is a syscall-surface design choice that doesn't surface in the abstract handle-table model. See the `HandleAlloc` row below for the DMA-side impl cross-reference.

The main `handles.cfg` keeps `SrvKObjs`, `AccountKObjs` and `OfferKObjs` empty: `Procs = {p1, p2}, TxKObjs = {kx}, HwKObjs = {kh}, Rights = {R, T}, Caps = {C, HW}, CapHwCreate = HW, CapHostowner = C` — **1,214,055 distinct states**. Each other partition has a small clean cfg of its own: `handles_srv.cfg` (`SrvKObjs = {ks1, ks2}`, the walk) 6,696, `handles_account.cfg` 5,400, and `handles_offer.cfg` (one kobj whose device opted in) 679,182. `specs/check-handles.sh` runs all 21 cfgs, pins the clean counts and judges each red one by the NAME of its invariant. The counts before 2026-12-22 were larger (51,744,096 for `handles.cfg`), because every clean cfg also carried the sessions and the handles that had crossed over them. Control, run the same day: the old model with only its session and transfer steps taken out of `Next` gives the new counts exactly, for `handles.cfg` and `handles_descriptor_tx.cfg`. Offers are explored in `handles_offer.cfg` alone, so no clean cfg has an offer and a hardware kobj together; the laws speak of one kobj at a time. Buggy configs:

| Config | Flag | Invariant violated |
|---|---|---|
| `handles_buggy_elevate.cfg` | `BUGGY_ELEVATE = TRUE` | `RightsCeiling` |
| `handles_buggy_hw.cfg` | `BUGGY_HW_TRANSFER = TRUE` | `HwHandlesAtOrigin` |
| `handles_buggy_direct.cfg` | `BUGGY_DIRECT_TRANSFER = TRUE` | `CrossesOnlyByRule` |
| `handles_buggy_caps.cfg` | `BUGGY_CAPS_ELEVATE = TRUE` | `CapsCeiling` |
| `handles_buggy_hw_dup.cfg` | `BUGGY_HW_DUP = TRUE` | `NoHwDup` |
| `handles_buggy_hw_overlap.cfg` | `BUGGY_HW_OVERLAP = TRUE` | `HwResourceExclusive` |
| `handles_buggy_hw_nocap.cfg` | `BUGGY_HW_CREATE_NO_CAP = TRUE` | `HwHandleImpliesCap` |
| `handles_buggy_rfork_elevate.cfg` | `BUGGY_RFORK_ELEVATE = TRUE` | `CapsCeiling` (dynamic ceiling) |
| `handles_buggy_spawn_fds_elevate.cfg` | `BUGGY_SPAWN_FDS_ELEVATE = TRUE` | `SpawnFdsRightsMonotonic` |
| `handles_buggy_rfork_hostowner.cfg` | `BUGGY_RFORK_HOSTOWNER = TRUE` | `CapsCeiling` (elevation-only strip) |
| `handles_buggy_srv_walk_tx.cfg` | `BUGGY_SRV_WALK_TX = TRUE` | `WalkChildIsSrv` |
| `handles_buggy_account.cfg` | `BUGGY_ACCOUNT_TRANSFER = TRUE` | `AccountHandlesAtOrigin` |
| `handles_buggy_offer_any_device.cfg` | `BUGGY_OFFER_ANY_DEVICE = TRUE` | `OffersOptIn` |
| `handles_buggy_spawn_srv.cfg` | `BUGGY_SPAWN_SRV = TRUE` | `SrvHandlesAtOrigin` |

MM-1c (2026-11-04) adds `AccountKObjs`, `BuggyAccountTransfer` and `AccountHandlesAtOrigin`. `handles_account.cfg` is the clean proof with the partition non-empty. With the conjunct removed, `handles_buggy_account.cfg` ran clean through 1,520,640 distinct states (measured 2026-11-04, on the model with sessions), which is the control that the invariant is what catches it.

| Spec action | Source location | Notes |
|---|---|---|
| `Init` | `kernel/handle.c::handle_table_alloc` + `kernel/proc.c::proc_init` (kproc.caps = CAP_ALL at line 199) | Per-Proc handle table allocated empty; kproc (= ProcRoot) starts with `caps = CAP_ALL` and `proc_ceiling = Caps`. Every other Proc starts with `caps = {}` and `proc_ceiling = {}` (via `KP_ZERO` in `proc_alloc`). |
| `HandleAlloc(p, k, granted)` | `kernel/handle.c::handle_alloc(struct Proc *, kobj_kind, kobj_t, rights_t)` (P2-Fc) + cap-gated entries in `kernel/syscall.c::sys_mmio_create_handler` / `sys_irq_create_handler` (P4-Ib) / `sys_dma_create_handler` (P4-Ic5b1b) | Kernel allocates a fresh kobj k of statically-typed kind, grants `granted` rights to proc p. Sets origin_rights[k] = granted permanently. The P4-Ib hw-kobj precondition `CapHwCreate \in proc_caps[p]` is enforced syscall-side via `__atomic_load_n(&p->caps, __ATOMIC_ACQUIRE) & CAP_HW_CREATE`. P4-Ic5b1b: the DMA-side `sys_dma_create_handler` allocates buddy pages via `alloc_pages` and wraps the resulting contiguous PA range in a `KObj_DMA` via `kobj_dma_create(size)` before calling `handle_alloc(p, KOBJ_DMA, rights, k)`. Distinct from MMIO: the PA is chosen by the kernel (not the caller), guaranteeing freshness; the buddy allocator's per-allocation partitioning is the structural enforcement of `HwResourceExclusive` for DMA kobjs (no shared global claim table needed). |
| `HandleClose(p, h)` | `kernel/handle.c::handle_close(struct Proc *, hidx_t)` (P2-Fc) | Releases h from p's table. Decrements kobj's refcount; cascades to burrow_unref / kobj_mmio_unref / kobj_irq_unref / kobj_dma_unref (P4-Ic5b1b) if last handle. |
| `HandleDup(p, h, new_rights)` | `kernel/handle.c::handle_dup(struct Proc *, hidx_t, rights_t new_rights)` (P2-Fc + P4-Ib hw reject) | Creates a fresh handle in p's table sharing h's kobj with rights ⊆ h.rights. Rejects elevated rights with -EINVAL; **rejects hw-kobj kinds entirely** (NoHwDup, P4-Ib). |
| (no action of its own) | `kernel/handle.c::handle_move_to` (`SYS_HANDLE_DUP_TO` with `SYS_HANDLE_MOVE`, operator vote 219) | A handle changes its number. The model's `handles[p]` is a set of records without numbers, so a move into a free number changes nothing in it and one onto a live number is that handle's `HandleClose`. It is why the alias gate (NoHwDup, the /srv and Loom pins) does not apply: no second handle exists at any point, both slots changing in one hold of the table lock. |
| `BuggyDupElevate(p, h, new_rights)` | (none — bug class statically prevented) | The impl's `handle_dup` checks `(new_rights & h->rights) == new_rights` (subset test) before insert. A future caller that bypasses this check would re-introduce the bug. |
| `Offer(src, dst, h, new_rights)` | `kernel/mycelium.c::mycelium_offer`, `offer_check_locked` | The Dev opt-in test (`Dev.offer_kind`) and `RIGHT_TRANSFER` before anything waits. |
| `Claim(dst, o, new_rights)`, `Drop(o)` | `mycelium_claim` (`claim_accepts`, `handle_install_group_locked`), `mycelium_drop` | The claimer installs into its own table, with the rights it asked for, none beyond those offered. |
| `BuggyHwTransfer(src, dst, h, new_rights)` | (none — bug class statically prevented) | No path that crosses a Proc boundary has a case for KObj_MMIO/IRQ/DMA/Interrupt. `_Static_assert` over the kobj_kind enum ensures every kind is accounted for; a future addition that's transferable must be added explicitly. |
| (NO spec action -- a declared MODEL GAP, 2026-09-21) | `kernel/syscall.c::sys_seat_import_handler` (`SYS_SEAT_IMPORT` = 122) | The ONE kernel-mediated exception to I-5 (ARCH section 28 I-5 row; `docs/GRAPHICAL-SAK-OWNERSHIP.md`). It mints a SECOND `KObj_DMA` handle, in a Proc that is not the creator, on a buffer the creator still holds -- so `HwHandlesAtOrigin`, read literally, does not describe the tree any more, and `handles.tla` has no action for it (the model's hw partition has exactly one holder per kobj). It is NOT `BuggyHwTransfer`: nothing moves (the creator keeps its handle, the import is a refcount pin via `kobj_dma_ref`), nothing is caller-named (the buffer is resolved by `weft_share_claim_from(share_id, peer.stripes)` -- a share the ACCEPTED CONNECTION PEER's live incarnation registered, never a PA or a handle index from the caller), and the admissible set is two kinds only (`dma->weave` / `dma->gpu_bo`; MMIO, IRQ, PCI, plain DMA, ANON and hostmem are refused). The caller must be the boot-designated seat service (`proc_is_seat_service`), hold `CAP_HW_CREATE`, and pass its own I-34 allowance (`allowance_permits` + `allowance_handle_alloc`, the revoke-raced two-step). Validated by PROSE + the in-session review (spec-first is suspended for new surfaces); if spec-first is re-enabled here, the owed change is an `ImportPin(svc, peer, k)` action plus `HwHandlesAtOrigin` weakened to "origin, OR the designated seat service through a live peer share", with a buggy cfg for the caller-named-buffer form. Runtime witness: `ls-graphical-sak*.exp` (the positive path); the refusal arms have NO kernel test yet -- owed. |
| `BuggyAccountTransfer(src, dst, h, new_rights)` | (none — bug class statically prevented) | The five-way partition's static asserts in `handle.h` and the same absent cases as `BuggyHwTransfer`. |
| `BuggyDirectTransfer(src, dst, h, new_rights)` | (none — bug class statically prevented) | No syscall places a handle in another Proc's table. |
| `BuggySpawnSrv(parent, child, h)` | `handle_table_endow` (`kernel/handle.c`) without its `handle_slot_may_alias` test, as spawn was until B-4 stage 5 | Test: `spawn_root.a_service_file_stays`. |
| `ReduceCaps(p, lost)` | (Phase 5+: future cap-drop syscall) | At v1.0 there is no in-kernel caller of capability reduction. The spec's precondition `CapHwCreate \in lost => no hw handles in p` (P4-Ib refinement) is forward-looking — the future syscall must enumerate `p->handles` and reject if any has `kobj_kind_is_hw(kind)` (R9 F150 implementer note in caps.h). |
| `BuggyCapsElevate(p, gained)` | (none — bug class statically prevented) | No impl syscall ever ORs in elevated bits to `p->caps`. Catch surface narrowed at P4-Ic3 to "bits beyond ceiling" (not "bits not currently held") — see F162 commentary in `handles.tla` near `BuggyCapsElevate`. |
| `BuggyHwDup(p, h, new_rights)` | (none — bug class statically prevented at P4-Ib) | `handle_dup` rejects when `h->obj->kind` is hw via the new `handle_kind_is_hw_kobj()` check. A future case that misses the hw kinds would re-introduce the bug. |
| `BuggyHwOverlap(p, k, granted)` | (none — bug class statically prevented at P4-Ib + P4-Ic2) | `kobj_mmio_create` rejects via `g_mmio_claims` overlap scan; `kobj_irq_create` rejects via `g_intid_claimed` bitmap. P4-Ic2 added kernel-MMIO-reservation (`kobj_mmio_reserve_kernel_ranges`) so userspace can't claim GIC/UART/ECAM/virtio-mmio either. |
| `BuggyHwCreateNoCap(p, k, granted)` | (none — bug class statically prevented at P4-Ib) | Syscall handlers gate on `__atomic_load_n(&p->caps, __ATOMIC_ACQUIRE) & CAP_HW_CREATE` before allocating. R9 F146 hardened the read to acquire-fence. |
| `RforkWithCaps(parent, child, granted)` | `kernel/proc.c::rfork_internal` (P4-Ic3, lines 469-538) + `rfork_with_caps` (lines 545-548) | Kernel-internal capability grant primitive. `child->caps = __atomic_load_n(&parent->caps, __ATOMIC_ACQUIRE) & caps_mask` enforces `granted \subseteq proc_caps[parent]` regardless of caller-supplied mask. The plain `rfork` is a delegate with `caps_mask = CAP_NONE`. **P5-hostowner**: the spec's `RforkWithCaps` now also strips `ElevationOnly` from the child's caps and ceiling (`granted \ ElevationOnly`); the impl strip — `& ~CAP_ELEVATION_ONLY` in `rfork_internal` — lands in P5-hostowner-b. |
| `BuggyRforkElevate(parent, child, gained)` | (none — bug class statically prevented at P4-Ic3) | The AND with `parent_caps` at line 499 of `rfork_internal` makes it impossible for the caller to elevate the child's caps above the parent's. A future refactor that replaces `&` with `=` or `\|` would re-introduce the bug. |
| `HostownerGrant(p)` | `kernel/devcap.c` use-file redemption (landed P5-hostowner-b; the A-4a clearance redeem shares the locked kind-branched core) | Models the `cap` device's `use`-file redemption: a console-attached Proc redeems a pending grant and the kernel ORs `CAP_HOSTOWNER` into its `caps` (the spec also raises `proc_ceiling`, modeling the legitimate authorization growth). corvus's passphrase + console gates are modeled in `corvus.tla::AdminElevate`; this action is the cap arithmetic only. The SOLE action admitting `CapHostowner` into any `proc_caps`. |
| `BuggyRforkNoStrip(parent, child, granted)` | (P5-hostowner-b — statically prevented once `rfork_internal` ANDs the child's caps with `~CAP_ELEVATION_ONLY`) | The bug: `rfork` omits the elevation-only strip, so an elevated parent leaks `CAP_HOSTOWNER` to a forked child that lacks `PROC_FLAG_CONSOLE_ATTACHED`. Caught by `CapsCeiling` — the child's ceiling is correctly stripped, its caps are not. |
| `WalkDerive(p, h, k)` | (P5-corvus-srv-impl-a3 — `kernel/devsrv.c` walk op) | Walking a `KObj_Srv` handle yields a fresh child Spoor; because `/srv` is its own Dev, the child kobj is structurally `KObj_Srv` (allocated in the `SrvKObjs` partition), via="walk", inheriting the parent handle's rights as its ceiling. |
| `BuggySrvWalkTx(p, h, k)` | (none — bug class prevented once `devsrv`'s walk op mints the child Spoor with the `KObj_Srv` kind) | The bug: the walk op constructs the child Spoor with a transferable kobj kind (or routes `/srv` through `dev9p`), so the child can 9P-transfer between Procs. Caught by `WalkChildIsSrv`. |

| Spec invariant | Source enforcement |
|---|---|
| `RightsCeiling` (every handle's rights ⊆ origin_rights of its kobj) | `handle_dup`'s subset check before insert; the same check in offer and claim (OWED). The kobj's origin_rights is set once at `handle_alloc` and never modified. |
| `HwHandlesAtOrigin` (every hw-typed handle held by origin proc) | No crossing path accepts a hw kind. `_Static_assert(KIND_COUNT == ...)` ensures every kind is enumerated. |
| `CrossesOnlyByRule` (no handle has via="direct") | No syscall writes another Proc's table. Today a handle crosses only at birth. |
| `OffersOptIn` (only an opted-in device's kobj is offered) | OWED, B-4 stage 5: a Dev flag, off by default. |
| `CapsCeiling` (every proc's caps ⊆ proc_ceiling[p]) | **At P4-Ic3 this is dynamic**: ProcRoot's ceiling is `Caps` at Init; non-root Procs start with ceiling `{}` (via `KP_ZERO`) and have their ceiling set by `RforkWithCaps` to `proc_caps[parent]` at fork time. Impl-side, `rfork_internal`'s AND-with-parent_caps clamps the child's caps to its newly-established ceiling. P5-hostowner adds one sanctioned post-fork growth — `HostownerGrant` (the `cap` device) — which raises `proc_caps[p]` AND `proc_ceiling[p]` together for the same Proc, so `CapsCeiling` still holds. `CapsCeiling` now also catches `BuggyRforkNoStrip`: an rfork that fails to strip the elevation-only cap leaves the child holding `CapHostowner` in its caps while its (correctly stripped) ceiling does not. |
| `NoHwDup` (no hw-kobj handle has via="dup") | `handle_dup` rejects when `h->obj->kind` is hw-kobj-kind via `handle_kind_is_hw_kobj()`. P4-Ib. |
| `HwResourceExclusive` (at most one alive handle per hw kobj across all procs) | `kobj_mmio_create`'s `g_mmio_claims` overlap scan + `kobj_irq_create`'s `g_intid_claimed` bitmap. P4-Ib + P4-Ic2 kernel-MMIO-reservation. **DMA case (P4-Ic5b1b)**: `kobj_dma_create` calls `alloc_pages` which returns a fresh contiguous page chunk per allocation; the buddy allocator's free-list partitioning structurally prevents two live `KObj_DMA` from sharing PA. No explicit claim table is needed because the page allocator IS the claim layer. |
| `HwHandleImpliesCap` (every hw-handle holder has CAP_HW_CREATE) | Syscall handlers gate on `__atomic_load_n(&p->caps, __ATOMIC_ACQUIRE) & CAP_HW_CREATE` before allocating. `ReduceCaps` (spec; future syscall) refuses to drop CAP_HW_CREATE while holding hw handles (R9 F150 implementer note). |
| `WalkChildIsSrv` (every via="walk" handle points at a `KObj_Srv` kobj) | `devsrv`'s walk op allocates the child Spoor with the `KObj_Srv` kind; `/srv` being its own Dev makes this structural. Pins CORVUS-DESIGN.md C-22 (the connection's kernel-stamped identity is unforgeable across a 9P walk). P5-corvus-srv-impl-a3 (the `devsrv` walk op). |
| `AccountHandlesAtOrigin` (every `KObj_Account` handle held by the Proc that made it) | `KOBJ_ACCOUNT` (and `KOBJ_ACCOUNT_WATCH`, which reads its holder's own) is absent from `KOBJ_KIND_TRANSFERABLE_MASK`, so `handle_slot_may_alias` refuses it to `handle_dup`, `handle_dup_to` and the fork copy, and `handle_table_endow` (a spawn's files) takes only `KOBJ_SPOOR`. `SPAWN_EXT_ACCOUNT` names the handle and gives the child none. `account.handle_is_the_control`, `account.fork_does_not_copy_the_handle`, `capacity-probe`'s `account-child` mode and `account-exec-closes`. |
| `SrvHandlesAtOrigin` (every `KObj_Srv` handle held by its origin proc) | `KObj_Srv` is non-transferable *structurally*: absent from `KOBJ_KIND_TRANSFERABLE_MASK` (so `kobj_kind_is_transferable(KOBJ_SRV)` is false), placed in the third partition `KOBJ_KIND_SRV_MASK`; three pairwise-disjoint + one completeness `_Static_assert` over the kobj_kind masks pin the partition. `handle_dup` rejects it via `!kobj_kind_is_transferable` (NoSrvDup). Any cross-Proc transfer path gates on `kobj_kind_is_transferable`, which excludes it. **Landed P5-corvus-srv-impl-a1** (the `KObj_Srv` kind + the masks + the `handle_dup` rejection). |

### P2-Fa landed

- `handles.tla` (~530 LOC TLA+) + 5 cfg files (1 clean + 4 buggy variants).
- Kobj universe partitioned into `TxKObjs` ∪ `HwKObjs` (set-based, no function-valued constants — clean for TLC).
- Provenance tags `via \in {"orig", "dup", "9p", "direct"}` capture handle origin; only the buggy variant produces "direct".
- Per-handle `origin_proc` field tracks where a handle was first granted; preserved by all transfer paths.
- Per-kobj `origin_rights` ceiling set at `HandleAlloc` and never modified.
- Per-Proc `proc_caps` modeled with ProcRoot ceiling = Caps and other Procs' ceiling = {}; `BuggyCapsElevate` violates only on non-root procs.
- Abstract 9P session set; OpenSession/CloseSession lifecycle (replaced by offers, 2026-12-22).
- Five state invariants: `TypeOk`, `RightsCeiling`, `HwHandlesAtOrigin`, `OnlyTransferVia9P` (now `CrossesOnlyByRule`), `CapsCeiling`.

### P2-Fc impl targets (next chunk)

- `kernel/include/thylacine/handle.h` — Handle struct (kobj_kind + rights + kobj pointer).
- `kernel/handle.c` — `handle_table_alloc`, `handle_alloc`, `handle_close`, `handle_dup`, `handle_get`. A per-Proc table that grows by blocks, up to the Proc's limit.
- `struct Proc` extended with `struct HandleTable handles`.
- New tests: `handles.alloc_close_smoke`, `handles.rights_monotonic`, `handles.dup_elevate_rejected`, `handles.full_table_oom`.
- `_Static_assert(KIND_COUNT == ...)` over the kobj_kind enum to pin the type set at compile time.

### Deferred

- **Offers**: the model lets one offer wait at a time and does not say which connection it waits on. `mycelium.tla` does.
- **rfork capability mask (Phase 5+)**: `proc_caps` and ReduceCaps actions are forward-looking. v1.0 rfork only supports RFPROC; capability mask via syscall surface in Phase 5+.
- **Per-Proc handle-table growth**: the table grows on demand (vote M116). This spec is agnostic to the table's representation, since handles[p] is just a set; the growth is in handle_slots.tla.
- **What a crossing costs**: `Offer` leaves the sender's handle where it is, and an offer holds a reference of its own. Counting both is `mycelium.tla`'s `Paid` and `WithinLimit`.

## burrow.tla — P2-Fb spec (impl at P2-Fd; finalized at P4-N)

Status: **BURROW refcount + mapping lifecycle proven across ANON + MMIO + DMA; impl finalized at P4-N (R13 audit close); the I-32 charge record's settlement modeled since AS-R9 (2026-10-19).** Models the dual-refcount discipline for Virtual Memory Objects per ARCH §19. Pins ARCH §28 invariant I-7 (pages live until last handle closed AND last mapping unmapped). The dual-count semantics are type-independent; the spec models the abstract domain that all three backing types (ANON / MMIO / DMA) share — each type's distinct backing-resource discipline (alloc_pages / KObj_MMIO / KObj_DMA) is impl-level and converges on the same NoUseAfterFree invariant at the spec level.

TLC-clean at `VmoIds = {v1, v2}, MaxRefs = 2, Threads = {t1, t2}` — 100 distinct states explored; depth 11. The charge record adds no states to the clean model (it is a function of `pages_alive` there) and the three-step drop is disabled outside its own flag, so the count is the P4-N one; this TLC reports the depth as 11 where P4-N's v1.8.0 reported 9, and main's pre-AS-R9 model gives the same 100 and 11 under it. Buggy configs (one run each under `-workers auto`, 2026-10-19: a buggy run stops at its first violation, so the count varies with worker scheduling -- `specs/check-burrow.sh` judges the NAMED invariant, never the count):

| Config | Flag | Invariant violated | Distinct states |
|---|---|---|---|
| `burrow_buggy_free_on_close.cfg` | `BUGGY_FREE_ON_HANDLE_CLOSE = TRUE` | `NoUseAfterFree` (premature) | 62 |
| `burrow_buggy_free_on_unmap.cfg` | `BUGGY_FREE_ON_UNMAP = TRUE`        | `NoUseAfterFree` (premature) | 52 |
| `burrow_buggy_never_free.cfg`    | `BUGGY_NEVER_FREE = TRUE`           | `NoUseAfterFree` (delayed)   | 56 |
| `burrow_buggy_claim_restore.cfg` | `BUGGY_CLAIM_RESTORE = TRUE` (`VmoIds = {v1}`) | `NoRecordAfterFree` (the restore writes the record into a Burrow a sibling claim's drop freed, or the freeing drop leaves it behind) | 266 |
| `burrow_buggy_claim_restore_ledger.cfg` | the same flag, judged on `TypeOk` + `RefundExactlyOnce` alone | `RefundExactlyOnce` (the charge outlives its Burrow, never refunded) | 343 |

| Spec action | Source location | Notes |
|---|---|---|
| `Init` | `kernel/burrow.c::burrow_init` (P2-Fd) | SLUB cache for struct Burrow. No VMOs alive at boot. |
| `VmoCreate(v)` | `kernel/burrow.c::burrow_create_anon(size)` (P2-Fd) <br> `kernel/burrow.c::burrow_create_mmio(struct KObj_MMIO *)` (P4-Ic1) <br> `kernel/burrow.c::burrow_create_dma(struct KObj_DMA *)` (P4-Ic5b1b) | Three type-specific constructors; all set `handle_count = 1` + `mapping_count = 0` + `magic = VMO_MAGIC`. ANON allocates buddy pages; MMIO + DMA each `kobj_*_ref` the underlying hw-backed kobj for the Burrow's lifetime. Returns the new BURROW; the caller's `handle_alloc` wraps it in a Handle. |
| `HandleOpen(v)` | `kernel/burrow.c::burrow_ref(struct Burrow *)` (P2-Fd) | Increments handle_count. Called from `handle_acquire_obj` + `handle_dup` (intra-Proc). Type-agnostic. Single-CPU at v1.0 (Phase 5+ adds atomics per `handles.tla`'s ConcurrencyExtension). |
| `HandleClose(v)` | `kernel/burrow.c::burrow_unref(struct Burrow *)` (P2-Fd); since AS-R9 every handle drop decides in `burrow_unref_settled_in` (the decrement, the dual check and the charge claim in one `v->lock` hold) | Decrements handle_count. If both counts reach 0, calls `burrow_free_internal` which type-dispatches: ANON → `free_pages`; MMIO → `kobj_mmio_unref`; DMA → `kobj_dma_unref`. Clobbers `magic = 0` before `kmem_cache_free` (R9 F148 discipline; closed at R13 F213 / P4-N). |
| `BuggyFreeOnHandleClose(v)` | (none — bug class statically prevented) | The impl's `burrow_unref` checks BOTH counts before calling `burrow_free_internal`: `if (h_count == 0 && m_count == 0)`. `burrow_free_internal` additionally asserts both counts == 0 on entry (extincts on violation). A future caller that bypasses the check fails fast at the inner assertion. |
| `Settle(v, final)` (inside `HandleClose` / `UnmapVmo`) | `kernel/burrow.c::burrow_charge_claim_locked` (static), called inside the `v->lock` hold of `burrow_unref_settled_in` and `burrow_release_mapping_settled_deferred` | The final drop takes the record in the same hold that decides finality and returns the pages as a scalar; the caller refunds it outside the leaf lock. The model folds the refund into the step: the amount is the dropping thread's private value by then, so no interleaving the ledger can observe is lost. The two reasons to settle before the region ends, `shared_out` and the payer's last mapping of a region nobody holds by handle, and a payer without a record (`VMA_FLAG_WHOLE`) are not modeled: the model has one space. `addrspace.a_block_goes_back_with_the_last_mapping` and `addrspace.a_region_shared_out_is_paid_for_to_the_last` witness them. |
| `MapVmo(v)` | `kernel/burrow.c::burrow_acquire_mapping(struct Burrow *)` (P3-Db) | Increments mapping_count. Called from `vma_alloc` (which is called by `burrow_map` — the high-level entry from `SYS_MMIO_MAP` / `SYS_DMA_MAP` / `exec.c`). Type-dispatched liveness check ensures the backing resource (pages / kobj_mmio / kobj_dma) is still alive. |
| `UnmapVmo(v)` | `kernel/burrow.c::burrow_release_mapping(struct Burrow *)` (P3-Db); since AS-R9 every mapping drop decides in `burrow_release_mapping_settled_deferred` | Decrements mapping_count. Called from `vma_free`. Same dual-check on free as `burrow_unref`. |
| `BuggyFreeOnUnmap(v)` | (none — bug class statically prevented) | Same dual-check as BuggyFreeOnHandleClose; structural guarantee. |
| `ClaimBeforeDrop(t, v, k)` / `DropAfterClaim(t)` / `SettleAfterDrop(t)` | (none since AS-R9 — the functions are deleted) | The pre-AS-R9 shape at main's five sites (`loom.c` x2, `weft.c` x2, `vma_detach_range_in`): `burrow_charge_claim`, then `burrow_unref_freed` / `burrow_release_mapping_freed`, then `burrow_charge_restore` when the drop did not free, each its own `v->lock` hold. `Held(v, k)` keeps two threads from dropping one ref. |
| `BuggyNoFreeHandleClose(v) / BuggyNoFreeUnmap(v)` | (none — bug class statically prevented) | The impl's `burrow_unref` and `burrow_release_mapping` always evaluate the dual-check at decrement time; no codepath skips the free transition when both counts reach 0. |

| Spec invariant | Source enforcement |
|---|---|
| `RefcountConsistent` (counts = 0 if not in vmos) | The impl's struct Burrow is allocated/freed via SLUB; counts are part of the struct. Before allocation: no struct Burrow exists, so counts are not addressable; "not in vmos" maps to "no Burrow struct allocated yet." After `burrow_free_internal` (counts reach 0 + magic clobbered), subsequent `burrow_ref` / `burrow_acquire_mapping` extincts via the magic check (`v->magic != VMO_MAGIC`), pinning the "freed Burrows must not be referenced" half of `RefcountConsistent`. |
| `NoUseAfterFree` (pages alive iff at least one count > 0) | `burrow_unref` and `burrow_release_mapping` both check `(handle_count == 0 AND mapping_count == 0)` after their decrement; if true, free via `burrow_free_internal`. The dual check is the runtime enforcement of I-7. `burrow_free_internal` additionally asserts both counts == 0 at entry — defense-in-depth against a hypothetical bypassing caller. The type-dispatched switch in `burrow_free_internal` releases the per-type backing resource (free_pages / kobj_mmio_unref / kobj_dma_unref) symmetrically with `burrow_create_*`'s ref-acquire. |
| `NoRecordAfterFree` (the record is only ever on a live Burrow) | No API writes a record after a drop: the claim runs inside the drop's hold, and the only other writer, `burrow_charge_record`, stamps a region nobody else can reach yet. `burrow_free_internal` clobbers `magic`, so a stray write would meet the magic checks. |
| `RefundExactlyOnce` (no double refund; a freed Burrow's charge has been refunded) | `burrow_charge_claim_locked` is read-and-clear under the leaf lock and qualifies only for `payer`'s own address space; the settled cores return the amount once, and each caller refunds on a nonzero scalar. |

### Files

- `specs/burrow.tla` (~520 LOC TLA+) + 6 cfg files (1 clean + 5 buggy variants), judged by `specs/check-burrow.sh`: the clean count pinned, each buggy cfg on the invariant it names (the three older ones now list their invariants one by one so TLC can name it).
- `kernel/include/thylacine/burrow.h` — `struct Burrow` (magic + type + size + page_count + handle_count + mapping_count + pages + order + kobj_mmio + kobj_dma + pa); `enum burrow_type` (ANON / MMIO / DMA / INVALID).
- `kernel/burrow.c` — `burrow_init`, `burrow_create_anon`, `burrow_create_mmio`, `burrow_create_dma`, `burrow_ref`, `burrow_unref`, `burrow_acquire_mapping`, `burrow_release_mapping`, `burrow_map`, `burrow_unmap`, `burrow_free_internal` (static; clobbers magic before `kmem_cache_free`), diagnostic accessors.
- `kernel/test/test_burrow.c` + `kernel/test/test_burrow_mmio.c` + `kernel/test/test_burrow_map_proc.c` — 30+ tests covering refcount lifecycle, map/unmap, dual-count interleavings, magic-check rejection paths, MMIO/DMA type dispatch.

### Deferred / Phase 5+

- **File-backed VMOs (VMO_FILE) post-v1.0**: integration with Stratum's page cache. Spec extension: VmoCreate variants per backing type; refcount mechanics unchanged.
- **Concurrent map/unmap and ref/unref (Phase 5+)**: at v1.0 the impl runs effectively single-CPU per Proc; Phase 5+ adds a per-Burrow lock OR atomic-only operations. The spec is single-stepping (atomic transitions); Phase 5+ refinement may need finer-grained atomicity modeling. Cross-reference: `handles.tla`'s ConcurrencyExtension section.



## 9p_client.tla — P5-spec (Phase 5 entry; spec-first)

> **Currency note (RW-10, 2026-06-11).** Three impl arcs moved under this
> section after it was written: **#841** (the elected-reader restoration —
> lock never held across recv; multi-in-flight tag demux; `be_reader`
> election + hand-off; ARCH §21.10), **#845** (Tflush-on-abandon — the
> `awaiting_flush` tag state sits DIRECTLY on the modeled I-10 surface: an
> abandoned tag is not reusable until its Rflush), and **Loom-2b** (the
> pluggable-completion seam — `p9_rpc.on_complete` WAKE_RENDEZ vs POST_CQE).
> The spec's tag-uniqueness + fid-lifecycle invariants still hold over the
> as-built (the #841/#845 audits + the 4 buggy cfgs are the evidence); the
> action↔site rows below pre-date the restructure and their line numbers
> drifted.

Pins ARCH §28 invariants:

- **I-10** — Per-9P-session tag uniqueness.
- **I-11** — Per-9P-session fid identity is stable for fid's open lifetime.
  Since 2026-12-21 under recycled numbers (ARCH 21.12 part 4): `srv` and
  `server_fids` model a server that executes requests in any order, and
  `NumberExclusive` says no walk it has yet to execute names a number it has
  bound, or one another such walk names.

Plus two composition-layer properties from ROADMAP §7 + Stratum's
`OS-INTEGRATION.md` §3 (pipelined client correctness):

- **OutOfOrderCorrectness** — Rmessages match Tmessages by tag, not by
  arrival order. Captured via the `TagAndOpAccounting` invariant: the
  set of op_ids in `outstanding[]` equals `sent_ops \ completed_ops`.
  A misordered receive (BuggyOOOReceive) breaks the bijection.
- **FlowControl** — Outstanding-request cardinality bounded by
  `MaxWindow`. Back-pressure surfaces as Send-side blocking
  (precondition refusal), never as silent drop. Captured via
  `BoundedOutstanding`.

### Bug classes covered (executable counterexamples)

| Buggy cfg | Bug class | Invariant that catches |
|---|---|---|
| `9p_client_buggy_tag_collision.cfg` | Tag reuse before Rmsg arrival (alloc_tag returns in-use tag) | `TagAndOpAccounting` |
| `9p_client_buggy_fid_after_clunk.cfg` | IO on fid not in `bound_fids` (use after Tclunk) | `FidStability` (I-11) |
| `9p_client_buggy_ooo_match.cfg` | Rmsg with tag T paired with `outstanding[fake_t]`'s op (wrong-tag mis-match) | `TagAndOpAccounting` |
| `9p_client_buggy_unbounded.cfg` | Send fires past `MaxWindow` (no back-pressure) | `BoundedOutstanding` |
| `9p_client_buggy_free_at_tclunk.cfg` | A number is free once its Tclunk is sent, so the next walk names it while the server still has it bound | `NumberExclusive` (I-11) |
| `9p_client_buggy_free_at_abandon.cfg` | The number of a walk its caller abandoned is free at once, so a second walk names it while the server may still bind it | `NumberExclusive` (I-11) |
| `9p_client_buggy_bind_any_answer.cfg` | The client binds a walk's fid whatever the answer was, so it holds a fid the server refused | `BoundAtServer` |

### TLC posture

`specs/check-9p-client.sh` judges each cfg by the invariant it must report and
pins the distinct states (`-workers 1`; TLC 2026-12-21):

| cfg | Verdict | Distinct states |
|---|---|---|
| `9p_client.cfg` (correct) | No error | 29210 |
| `9p_client_buggy_tag_collision.cfg` | `TagAndOpAccounting` violated | 14 |
| `9p_client_buggy_ooo_match.cfg` | `TagAndOpAccounting` violated | 112 |
| `9p_client_buggy_async_clunk_tag_leak.cfg` | `TagAndOpAccounting` violated | 593 |
| `9p_client_buggy_fid_after_clunk.cfg` | `FidStability` violated | 9 |
| `9p_client_buggy_unbounded.cfg` | `BoundedOutstanding` violated | 41 |
| `9p_client_buggy_free_at_tclunk.cfg` | `NumberExclusive` violated | 346 |
| `9p_client_buggy_free_at_abandon.cfg` | `NumberExclusive` violated | 87 |
| `9p_client_buggy_bind_any_answer.cfg` | `BoundAtServer` violated | 86 |

The clean cfg has 3 tags, 3 fids (the root and two), `MaxWindow = 2` and
`MaxOps = 5`; the buggy ones 2 fids and `MaxOps = 3`, which is enough for each
to reach its violation. Until 2026-12-21 the model had no server: a walk could
name a number whose Tclunk was still out and every invariant held (197 distinct
states, clean).

### State machine

| Spec action | Wire-level event | Impl |
|---|---|---|
| `OpenSession` | `Tversion` + `Tattach` (handshake) | `kernel/9p_session.c::p9_session_send_version` + `p9_session_send_attach` + `p9_session_dispatch_rmsg` (Rversion → VERSIONED; Rattach → OPEN + bind root_fid). **Landed at P5-session.** |
| `CloseSession` | connection close + per-Proc cleanup | `kernel/9p_session.c::p9_session_close` (refuses while Inflight ≠ {}). **Landed at P5-session.** |
| `SendIO(t, fid)` — open / create | Send `Tlopen` / `Tlcreate` on tag `t` for `fid` (server-side fid state mutation; exclusive at the wire layer) | `kernel/9p_session.c::p9_session_send_lopen` + `p9_session_send_lcreate` (use `p9_build_tlopen` / `p9_build_tlcreate`). Send-time precondition: fid bound + no other in-flight op on fid. Dispatch handlers in `p9_session_dispatch_rmsg` for `op->kind ∈ {TLOPEN, TLCREATE}` populate `out->open_qid` + `out->open_iounit`. **Landed at P5-wire-io.** |
| `SendIO(t, fid)` — read / write | Send `Tread(offset, count)` / `Twrite(offset, count, data)` on tag `t` for `fid` (explicit-offset; concurrent ops permitted) | `kernel/9p_session.c::p9_session_send_read` + `p9_session_send_write` (use `p9_build_tread` / `p9_build_twrite`). Send-time precondition: fid bound. Dispatch handlers for `op->kind ∈ {TREAD, TWRITE}`; Tread surfaces zero-copy `out->read_data` + `out->read_count` (R111 caller-cap-bound applied against `s->negotiated_msize - 11`); Twrite surfaces `out->write_count`. **Landed at P5-wire-io.** |
| `SendIO(t, fid)` — getattr / statfs / readdir / fsync | Send `Tgetattr(request_mask)` / `Tstatfs` / `Treaddir(offset, count)` / `Tfsync(datasync)` (read-shaped; concurrent ops permitted) | `kernel/9p_session.c::p9_session_send_getattr` / `_statfs` / `_readdir` / `_fsync` (use the matching `p9_build_*`). Send-time precondition: fid bound. Dispatch handlers populate `out->attr` (Rgetattr, full statx record), `out->statfs` (Rstatfs), `out->readdir_count` + `out->readdir_data` zero-copy (Rreaddir, R111-bounded), or no payload (Rfsync). **Landed at P5-wire-meta.** |
| `SendIO(t, fid)` — setattr | Send `Tsetattr(valid, mode, uid, gid, size, atime, mtime)` on tag `t` for `fid` (mutation-shaped; fid-exclusive) | `kernel/9p_session.c::p9_session_send_setattr` (uses `p9_build_tsetattr`). Send-time precondition: fid bound + no other in-flight op on fid. Dispatcher: Rsetattr is body-empty header validation. **Landed at P5-wire-meta.** |
| `SendIO(t, fid)` — symlink / mknod / link / mkdir / unlinkat / renameat | Send `Tsymlink` / `Tmknod` / `Tlink` / `Tmkdir` / `Tunlinkat` / `Trenameat` (read-or-mutation-shaped; concurrent ops on same dfid permitted) | `kernel/9p_session.c::p9_session_send_symlink` / `_mknod` / `_link` / `_mkdir` / `_unlinkat` / `_renameat` (use the matching `p9_build_*`). Send-time precondition: dfid bound (+ fid bound for link). Dispatcher: qid-shape Rmsgs populate `out->created_qid`; empty-body Rmsgs are header-only validation. **Landed at P5-wire-mutation.** |
| `SendIO(t, fid)` — readlink | Send `Treadlink` on tag `t` for `fid` (read-shaped; concurrent permitted) | `kernel/9p_session.c::p9_session_send_readlink` (uses `p9_build_treadlink`). Send-time precondition: fid bound. Dispatcher: surfaces zero-copy `out->readlink_target` + `out->readlink_target_len`. **Landed at P5-wire-mutation.** |
| `SendIO(t, fid)` — rename | Send `Trename(fid, dfid, name)` on tag `t` (mutation-shaped; fid-exclusive — server-side identity moves) | `kernel/9p_session.c::p9_session_send_rename` (uses `p9_build_trename`). Send-time precondition: fid + dfid bound + no other in-flight op on fid. Dispatcher: Rrename is body-empty header validation. **Landed at P5-wire-mutation.** |
| `SendClunk(t, fid)` — async | `p9_client_clunk_async` (FID-LIFECYCLE): the fire-and-forget Tclunk. The SPEC IS UNCHANGED for the clean model -- SendClunk already unbinds at send + holds the tag until `ReceiveOp(t)` frees it, and the spec never modeled a blocking submitter; `ReceiveOp` on a clunk tag IS the ownerless drain (who drains is below the abstraction; impl: a later op's elected reader via the #845 dispatch arm -> `clear_outstanding`). NEW buggy action `BuggyAsyncClunkLeakReceive` (+ `9p_client_buggy_async_clunk_tag_leak.cfg`): the ownerless Rclunk consumed off the wire WITHOUT freeing the tag -- a permanently burned `outstanding[]` slot; caught by `TagAndOpAccounting`. Its fid's number is held until that receive (`Reserved`), as the code holds the slot until the Rclunk (`slot_release`). | |
| `SendIO(t, fid)` — weft | Send `Tweft(fid)` on tag `t` (Weft-6; read-shaped — queries the flow's stable share_id + ring geometry; idempotent on the netd side; concurrent ops permitted) | `kernel/9p_session.c::p9_session_send_weft` (uses `p9_build_tweft`). Send-time precondition: fid bound. Dispatcher: the `op->kind == P9_TWEFT` arm populates `out->weft_geom` by value (no rmsg alias) via `p9_parse_rweft`; no fid-table mutation. `kernel/9p_client.c::p9_client_weft` copies the geom out. **Landed at Weft-6a-1.** This composes the existing `SendIO`/`ReceiveOp` tag-and-fid machinery (no `9p_client.tla` change; the buggy cfgs re-ran green). |
| `SendIO(t, fid)` — lock / getlock | `Tlock` / `Tgetlock` on tag `t` for `fid` (read-shaped; B-3h) | `kernel/9p_session.c::p9_session_send_lock` / `p9_session_send_getlock`, driven by `kernel/9p_client.c::p9_client_lock` / `p9_client_getlock` |
| `SendIO(t, fid)` — other families | `Tsync` / `Treflink` / `Tfallocate` / `Tfadvise` / xattr family on tag `t` for `fid` | Wire builders deferred to P5-wire-lock / -xattr / -stratum-ext; session-side dispatch handlers extend `p9_session_dispatch_rmsg` at each landing. |
| `SendWalk(t, src, new)` | Send `Twalk(fid=src, newfid=new, n_names=N)` on tag `t` | `kernel/9p_session.c::p9_session_send_walk` (uses `p9_build_twalk`). Send-time precondition: src bound, new not bound, new ≠ root, no other in-flight op on new. **Landed at P5-session.** |
| `SendClunk(t, fid)` | Send `Tclunk(fid)` on tag `t`; Send-time unbind | `kernel/9p_session.c::p9_session_send_clunk` (uses `p9_build_tclunk`). Send-time-unbinds fid from `bound_fids` BEFORE storing the outstanding entry. Send-time precondition: fid bound, fid ≠ root, no other in-flight op on fid. **Landed at P5-session.** |
| `Reserved(f)` in `SendWalk` | A walk's build takes a number no request without an answer holds | `kernel/9p_session.c::walk_slot` (the lowest FREE slot) + `slot_reserve`; for mkdir's second fid `p9_session_hold_slot` takes the number before the Tmkdir and `p9_session_send_walk_held` builds the walk into it (outside the model: no other request is handed the number meanwhile); `slot_release` frees it at the Rclunk, a refused or partial walk, a take-back that sent nothing, or the Rflush. Witnesses: `9p_fid_table.reuse_after_release`, `9p_fid_table.flushed_walk_holds_slot`. |
| `Abandon(t)` / `ServerCancel(t)` | A walk's caller gives up and a Tflush goes out; the server answers it by never executing a walk it had not started | `kernel/9p_client.c`'s Tflush on abandon (#845): the tag waits for the Rflush (`awaiting_flush`) and the slot with it (`holds_slot`); a late Rwalk binds the fid and the orphan sink clunks it. |
| `ServerExecute(t)` / `ServerRefuse(t)` | The server's side, in any order | Stratum and the in-tree servers: a fid is gone before its Rclunk is sent, and a refused or partial walk binds nothing. |
| `ReceiveOp(t)` | Receive `Rmsg.tag == t`; apply mutation per stored op kind | `kernel/9p_session.c::p9_session_dispatch_rmsg` (uses `p9_peek_header` + per-type `p9_parse_*`). Tag-indexed lookup pairs Rmsg with the correct outstanding op; Rlerror handled as a generic error response without fid mutation; type-mismatch rejected. **Landed at P5-session.** The model's Send puts tag and frame on the wire in one step, so a reply always follows its request. In the code a tag is taken before its frame is on the wire, and `kernel/9p_client.c::demux_frame_locked` latches the session dead on a reply on any active tag whose frame has not reached the wire (`struct p9_outstanding::sent`, set at every push; R19 and R20, 2026-12-08), which keeps the code inside the model; the spec and its cfgs are unchanged. |

### Modeling abstractions

- One 9P session modeled. Cross-session isolation is the server's
  responsibility (Stratum's `namespace.tla` + `fid.tla`); Thylacine's
  client has nothing to enforce there.
- Op kinds collapsed to `{walk, clunk, io}`. The 9P2000.L baseline ops
  (`Tlopen`, `Tlcreate`, `Tsymlink`, `Tmknod`, `Trename`, `Treaddir`,
  `Tstatfs`, `Tgetattr`, `Tsetattr`, `Treadlink`, `Tlock`, `Tgetlock`,
  `Tlink`, `Tmkdir`, `Trenameat`, `Tunlinkat`) plus Stratum extensions
  (`Tsync`, `Treflink`, `Tbind`/`Tunbind`, `Txattrwalk` family) all
  collapse into the `io` kind for spec purposes — the invariants don't
  depend on per-op semantics.
- `SendClunk` requires no other in-flight op on the same fid (canonical
  client discipline). Tclunk's Send-time unbind models the client's
  intent: no further ops on this fid even while the Rmsg is in flight.
- Tracking per-op `op_id` (monotonic, distinct across all sends) lets
  the spec's invariants distinguish two ops on the same fid + tag-slot
  reuse pattern.

### Files

| Spec | File |
|---|---|
| Module | `specs/9p_client.tla` |
| Correct cfg | `specs/9p_client.cfg` |
| Buggy: tag collision | `specs/9p_client_buggy_tag_collision.cfg` |
| Buggy: fid after clunk | `specs/9p_client_buggy_fid_after_clunk.cfg` |
| Buggy: out-of-order match | `specs/9p_client_buggy_ooo_match.cfg` |
| Buggy: unbounded outstanding | `specs/9p_client_buggy_unbounded.cfg` |
| Buggy: ownerless Rclunk leaks its tag | `specs/9p_client_buggy_async_clunk_tag_leak.cfg` |
| Buggy: number free at the Tclunk | `specs/9p_client_buggy_free_at_tclunk.cfg` |
| Buggy: number free at the abandon | `specs/9p_client_buggy_free_at_abandon.cfg` |
| Buggy: a refused walk binds | `specs/9p_client_buggy_bind_any_answer.cfg` |
| Checker | `specs/check-9p-client.sh` |

### Phase 5 impl progress

- ✅ **P5-wire** (landed `1aa4826` / `42e87ed`) — `kernel/9p_wire.c` 9P2000.L codec (handshake + navigation + clunk bring-up subset). 15 unit tests.
- ✅ **P5-session** (landed `16d6c80` / `a8eddd0`) — `kernel/9p_session.c` state machine: tag pool (bitmap over `outstanding[64]`), fid table (linear array, swap-with-last unbind), state-machine INIT→VERSIONED→OPEN→CLOSED, Send-side preconditions enforcing every spec discipline, Receive-side tag-indexed dispatch with type-match validation + Rlerror surfacing. 17 unit tests covering bug-class shapes that match the spec's 4 buggy cfgs (TagCollision attacked indirectly via flow-control; FidAfterClunk + OOO-match + UnboundedOutstanding directly).
- ✅ **P5-wire-io** (landed `3aa508c` / `f06fe12`) — codec extension: Tlopen/Rlopen, Tlcreate/Rlcreate, Tread/Rread, Twrite/Rwrite. Session-level send APIs (`p9_session_send_lopen` / `_lcreate` / `_read` / `_write`) with fid-exclusivity rules (lopen/lcreate exclusive; read/write concurrent-permitted). R111 caller-cap-bound applied at `p9_parse_rread`. 15 new unit tests (7 wire + 8 session); test count 276 → 291.
- ✅ **P5-wire-meta** (landed `c95b194` / `c44970d`) — codec extension: Tgetattr/Rgetattr (statx-shape), Tsetattr/Rsetattr, Treaddir/Rreaddir, Tstatfs/Rstatfs, Tfsync/Rfsync. New structs `p9_attr`, `p9_setattr`, `p9_statfs`. New `p9_unpack_dirent` for consumer-side dirent-stream traversal. Session-level send APIs with fid-exclusivity rules (getattr/statfs/readdir/fsync concurrent-permitted; setattr exclusive). R111 caller-cap-bound applied at `p9_parse_rreaddir`. 15 new unit tests (7 wire + 8 session); test count 291 → 306.
- ✅ **P5-transport** (landed `3f7c0e2` / `6a81bb7`) — `kernel/9p_transport.c` + `kernel/9p_transport_loopback.c`: frame-aware byte pipe + in-memory loopback backend + session composition helper. Vtable-driven; backends provide raw read/write semantics; transport core handles framing + partial-read aggregation. State machine INIT → OPEN → CLOSED + ERROR sink. `p9_transport_exchange` ties session.send + transport.send + transport.recv + session.dispatch into one call. **No new spec module** — the transport's invariants (FramingIntegrity, RequestResponseOrdering, NoMessageLoss) are mechanical at the request-response synchronous level; session-level invariants (`specs/9p_client.tla` I-10, I-11, FlowControl, OutOfOrderCorrectness) compose unchanged. When the first async backend lands (Phase 5+), the spec may be extended with connection states + multi-message-in-flight ordering. 9 new unit tests (lifecycle / round-trip / framing rejection / partial-read aggregation / backend-error transition / close idempotency / end-to-end session handshake / end-to-end session walk); test count 306 → 315.
- ✅ **P5-wire-mutation** (landed `c7daae7` / `97cc73f`) — codec extension completing the standard 9P2000.L surface: Tsymlink/Rsymlink, Tmknod/Rmknod, Trename/Rrename, Treadlink/Rreadlink, Tlink/Rlink, Tmkdir/Rmkdir, Trenameat/Rrenameat, Tunlinkat/Runlinkat. Three response shapes (empty / qid-only / string) share `parse_empty_body` + `parse_qid_body` helpers. Session-level send APIs with fid-exclusivity rules (Trename exclusive; other 7 concurrent-permitted). struct p9_dispatch_result extended with `created_qid` (symlink/mknod/mkdir) + `readlink_target` zero-copy. 19 new unit tests (8 wire + 11 session); test count 315 → 334. **No spec extension** — mutation ops collapse to SendIO at spec level.
- ✅ **P5-client** (landed `fc4f2ce` / `e1648ef`) — `kernel/9p_client.c` + header: 25 high-level op wrappers (lifecycle + handshake + path + IO + metadata + mutation) consolidating wire + session + transport into one callable surface. Each wrapper: `session.send → transport.exchange → result extraction → error mapping`. Signed-errno convention (0 / -EINVAL / -EBUSY / -EIO / -ecode). Internal field-by-field copy helpers replace implicit memcpy (kernel doesn't link libc). 13 new unit tests; test count 334 → 347. **No spec extension** — pure composition over spec'd layers.
- ✅ **P5-attach-dev** (landed `f7b2d6c` / `7786bf0`) — `kernel/dev9p.{c,h}`: Dev vtable proxying to the kernel 9P client; the bridge that realizes ARCH §9.6 "filesystem-as-Spoor". Walk → `p9_client_alloc_fid` + `p9_client_walk`; open / read / write / close all route through the client. Per-Spoor state in `Spoor->aux` is a `struct dev9p_priv { magic, client *, fid, fid_owned }`. Root Spoors don't own root_fid; walk-derived Spoors do. New `p9_client_alloc_fid` fid allocator on the client API. 9 new unit tests; test count 347 → 356. **No spec extension** — pure composition.
- ✅ **P5-attach-create** (landed `fa31e51` / `0e1a339`) — `kernel/9p_attach.{c,h}`: kernel-internal mount creation primitive; the body of the future `attach_9p` syscall. `struct p9_attached` heap-allocates the p9_client + recv_buf; create runs Tversion + Tattach; destroy clunks root_fid + tears down. Used by tests + the future P5-stratumd boot path. 4 new unit tests; test count 356 → 360. **No spec extension** — pure composition.
- ✅ **P5-attach-mount** (landed this chunk) — `kernel/territory.c` Territory mount table + `mount` / `unmount` kernel primitives + `specs/territory.tla` extension. Per ARCH §9.6.6: every filesystem entity is a Spoor; `mount` grafts one in a Territory holding one refcount per entry; `unmount` removes one entry. Spec extension adds Mount / Unmount / BuggyMountNoRefbump / BuggyUnmountNoRefdrop / BuggyDestroyLeak actions over `mounts: [Procs -> SUBSET (Paths X Spoors)]` + `refcount: [Spoors -> Nat]`; `MountRefcountConsistency` is the global invariant. 1 clean cfg + 4 buggy cfgs (cycle / mount-no-refbump / unmount-no-refdrop / destroy-leak); TLC verdicts all match expected. C-side `struct PgrpMount` (16 B) + extended Territory (80 B → 216 B); rename `unmount(territory, src, dst) → unbind(territory, src, dst)` to free the verb for the mount-table primitive. `territory_clone` deep-copies mounts + `spoor_ref` per entry; `territory_unref` final-release drops per-entry refs before kmem_cache_free. 7 new unit tests; test count 360 → 367. **User-visible `mount` syscall is DEFERRED** to P5-fd-syscalls — the kernel-internal C API is the v1.0 deliverable; ARCH §9.6 mapping is unchanged.
- ✅ **P5-attach-syscall** (landed this chunk) — `SYS_ATTACH_9P = 13` SVC handler in kernel/syscall.c. Takes tx_fd + rx_fd KOBJ_SPOOR pair + aname; drives Tversion + Tattach handshake; returns a KOBJ_SPOOR fd for the 9P tree's root. dev9p_priv extended with `attached_owner` + `adapter_to_free`; dev9p_close on a Spoor with attached_owner set tears down the entire attach session (destroy attached + unref transport spoors + kfree adapter). Userspace libt stub `t_attach_9p` matches kernel ABI. Kernel-internal rejection-path test covers handle_get pre-checks; happy-path integration test deferred to P5-attach-probe (needs a 9P-responder companion). **No spec extension** — pure composition over specs/9p_client.tla + specs/handles.tla + specs/pipe.tla.
- ✅ **P5-mount-syscall** (landed `bb778e6` / `fb4c2cd`) — `SYS_MOUNT = 14` + `SYS_UNMOUNT = 15` SVC handlers in `kernel/syscall.c`. Thin wrappers over `kernel/territory.c::mount` / `::unmount`. ABI: `SYS_MOUNT(source_spoor_fd, target_path_id, flags) → 0/-1`; `SYS_UNMOUNT(target_path_id) → 0/-1`. target_path_id is `path_id_t` (u32) at v1.0; string-path resolution waits on the future walk subsystem. Rights gate: source handle needs RIGHT_READ. Companion fix: `kernel/spoor.c::spoor_clunk` refactored to Plan 9 cclose semantics (dev->close runs ONLY when ref hits 0), with 5 site-changes in territory.c + dev9p.c switching `spoor_unref` → `spoor_clunk` at last-drop sites. Userspace libt stubs `t_mount` + `t_unmount` + flag macros. 9 new kernel-internal tests including the end-to-end mount-after-close lifecycle. **No spec extension** — `specs/territory.tla::MountRefcountConsistency` is preserved structurally; the spoor_clunk fix is an implementation refinement orthogonal to the spec.
- ✅ **P5-attach-probe** (landed this chunk) — userspace integration test of SYS_ATTACH_9P + SYS_MOUNT + SYS_UNMOUNT through a real EL0 Proc against a kernel-thread 9P responder. First Phase 5 test driving the full SVC dispatch + wire codec + dev9p + spoor-transport + pipe stack without loopback shortcuts. `/attach-probe` ELF binary (`usr/attach-probe/attach-probe.c`) + responder kthread + test framework (`kernel/test/test_attach_probe.c`). Probe expects fd 0 (tx) + fd 1 (rx) pre-installed in its handle table; responder owns the other ends of the two pipe pairs; loop reads framed Tmsgs → builds Rmsgs → writes back. Test asserts ≥ 2 messages handled (Tversion + Tattach) — Tclunk-on-root_fid rejected at session layer by design (specs/9p_client.tla::SendClunk precondition; root fids are session-scoped). 410/410 PASS × default + UBSan. Two-userspace-Proc design deferred until rfork(RFFDG) lands. **No spec extension** — pure composition.
- ✅ **P5-spoor-transport** (landed `0f45fc6` / `28b5cbb`) — `kernel/9p_spoor_transport.{c,h}`: adapter wrapping a Spoor pair into `struct p9_transport_ops`. send routes through `tx_spoor->dev->write` (loops on short writes); recv routes through `rx_spoor->dev->read` (single call; transport core aggregates partial frames); close clunks both Spoors iff `owns_spoors`. tx and rx may be the same Spoor (duplex) or distinct (pipe model). 9 unit tests including full end-to-end Tversion + Tattach composition through real Spoor I/O — until this chunk, every 9P test ran through the loopback-fn shortcut. **No spec extension** — pure plumbing.
- ✅ **P5-pipe** (landed this chunk) — `kernel/pipe.{c,h}`: Plan 9 `pipe(fd[2])` primitive at the kernel layer. Connected Spoor pair over a shared 4 KiB ring buffer with FIFO byte semantics. Non-blocking at v1.0 (read returns 0 on empty; write returns 0 on full; wrong-end → -1). Ring shared across two Spoors with per-endpoint priv; ring freed when both Spoors clunked. Production backend for P5-spoor-transport — the canonical e2e test runs full Tversion + Tattach handshake through two pipe pairs wired into a `p9_spoor_transport` adapter. dc='\|' matches Plan 9 9front + shell pipe glyph. **No spec extension** — ring correctness is local + structural; the missed-wakeup hazard (I-9) enters scope at the blocking variant. 10 new unit tests.
- ✅ **P5-pipe-blocking** (landed `431db3a` / `92be8b6`) — `specs/pipe.tla` + extended `kernel/pipe.c`. Spec models the wait/wake protocol with 8 clean actions (ReadDrain/ReadEof/ReadSleep/WriteAppend/WriteEpipe/WriteSleep/CloseWrite/CloseRead) + 4 buggy variants that elide the wake-after-mutation step. Invariants `NoStuckReader` + `NoStuckWriter` specialize ARCH §28 I-9 to the pipe's two-direction state machine. Composes with `specs/scheduler.tla::NoMissedWakeup` (atomic cond-check + sleep transition at the rendez API surface). C-side: per-pipe spin lock + 2 rendez wait queues + 2 EOF flags. devpipe_read / devpipe_write sleep when blocked; devpipe_close sets EOF + wakes the other side. 4 new multi-thread unit tests; 2 existing tests repurposed. TLC clean cfg + 4 buggy cfgs (verdicts match expected).
- ✅ **P5-fd-pipe** (landed this chunk) — SYS_PIPE SVC handler + KOBJ_SPOOR release/acquire wiring in `kernel/handle.c`. First userspace consumer of `kernel/pipe.c`. No-args SVC returns rd fd in x0 / wr fd in x1; -1 on failure. KOBJ_SPOOR is now reference-counted on the handle table (third kind after BURROW + hw): handle_close + proc_free's handle_table_free both tear down the underlying Spoor via spoor_clunk. 3 new kernel-internal tests covering: 2 distinct handle alloc; proc_free end-to-end release; one-end close keeps other alive. **No spec extension** — pure composition over specs/handles.tla + specs/pipe.tla.
- ✅ **P5-fd-rw** (landed this chunk) — SYS_READ = 9, SYS_WRITE = 10 SVC handlers + `uaccess_store_u8` primitive. Each handler validates user-VA range + handle rights (READ for read, WRITE for write), bounces through a 4 KiB stack scratch, routes to `dev->read` / `dev->write`. New `uaccess_store_u8` mirrors `uaccess_load_u8` with its own fixup-table entry; the existing fault dispatcher already handled write faults via userland_demand_page's VMA prot check. 4 new kernel-internal tests including end-to-end pipe round-trip (write 7 bytes via SYS_WRITE; read back via SYS_READ; FIFO order). Read-after-close test composes with `specs/pipe.tla::ReadEof`. **No spec extension** — pure composition.
- ✅ **P5-fd-syscalls** (landed this chunk — bundles P5-fd-close + P5-fd-dup + P5-fd-pipe-probe) — SYS_CLOSE = 11 + SYS_DUP = 12 SVC handlers + libt stubs (t_pipe / t_read / t_write / t_close / t_dup) + first userspace test binary /pipe-probe exercising the full pipe + read/write/close/dup cycle end-to-end. KOBJ_SPOOR acquire path verified via kernel-internal `sys_pipe.dup_spoor_handle_acquires_ref` test. Boot log marker: `pipe-probe: PASS`. **No spec extension** — pure composition; RightsCeiling enforcement via handle_dup's existing check.
- ⬜ **P5-wire-lock / -xattr / -stratum-ext** — extends the wire codec with the remaining (non-standard / extension) message families.

### Reference

- `stratum/docs/reference/20-9p.md` — Stratum's 9P2000.L server wire
  semantics (the canonical contract Thylacine binds to).
- `stratum/docs/reference/23-9p_client.md` — Stratum's reference
  C-side client (sync, one-op-at-a-time; Thylacine's kernel client
  pipelines per `ARCH §21`).
- `stratum/docs/OS-INTEGRATION.md` — OS-side integration manual.
- `ARCHITECTURE.md §10.2` + `§14` + `§28` — Thylacine-side dialect +
  integration + invariants.

## corvus.tla — P5-corvus-spec (Phase 5 corvus daemon; spec-first)

> **Currency note (RW-10, 2026-06-11).** (a) Rows below that map to
> `SYS_POST_SERVICE` / `SYS_SRV_CONNECT` / `SRV_CONN_PER_PROC_MAX` describe
> syscalls **retired at stalk-3c** — the as-built path is the per-territory
> `/srv` (post = `devsrv_create`, connect = open-on-`/srv` via
> `devsrv_open_connect`). (b) The spec treats the console-attach bit as
> one-way; the impl gained `proc_revoke_console_attached` (A-4c2/RW-7 —
> revocable on a LIVE Proc). No live violation (RW-6 F2 re-queries the live
> bit at the gates), but the spec under-models revocation — a re-model rides
> any future corvus-protocol change.

Status: **landed at P5-corvus-spec**. Models the corvus key-agent
daemon's session state machine + capability arithmetic + authorization
surface. Pins CORVUS-DESIGN.md §9 invariants C-3 (session user-binding
immutable), C-7 (unwrap refused for non-owner), C-11 (session-cap ×
Proc-cap orthogonal authorization), C-22 + C-23 (P5-corvus-srv: the
/srv per-connection transport — kernel-stamped peer identity), and the
§5.5 HostownerRequiresConsole rule. Implementation: P5-corvus-bringup-a
through -d landed (skeleton → wire → crypto → WRAP/UNWRAP); AUTH /
SESSION_CLOSE / UNWRAP are as-built; the AdminElevate / SessionTransfer
surface is later sub-chunks. The impl is a single `usr/corvus/src/
main.rs` — the `verbs/*.rs` paths below are the original intended
layout, not yet split out.

State universe at the model's cfg: Procs={p1,p2}, Users={u1,u2}, one
ProcCap (CapHostowner). Datasets identified by their owner user
(`Datasets == Users`, `DatasetOwner(d) == d`) — sidesteps TLC's config-
file limitation on record/function constants; the convention matches
the live system (`thylacine/users/<name>` dataset path).

Safety: TLC-clean — `corvus.cfg` explores 1,176,000,397 states /
121,784,148 distinct (re-measured 2026-10-27 at thread-model C5's close,
rolling TLC 2026.10.26, ~1 h on the Mac; the earlier pin, 186,493,573 /
21,641,580 at depth 32, predates P5-corvus-srv-impl's audit close, whose
append-only `connections_history` ledger multiplied the space and was never
re-pinned). The buggy rows' counts below are the original pins; the
2026-10-27 re-run used `-workers auto`, whose counts at a violation vary, and
every buggy cfg checks the `Invariants` conjunction, so TLC reports
`Invariants` violated rather than the conjunct named in the table. The
P5-corvus-srv-impl-a2 post-gate extension added the connection-layer
variables `service_marked` / `service_poster` (replacing the prior
one-shot `service_posted` BOOLEAN) / `service_posters`, the actions
`MarkMayPost` / `PostService(p)` / `ServiceTombstone`, the invariant
`ServicePosterEverMarked`, and the bug class `BuggyPostWithoutMarker`.

| Config | Flag | Invariant | Result | Distinct | Depth |
|---|---|---|---|---|---|
| `corvus.cfg`                              | all flags FALSE | `Invariants` | clean | 121784148 | — |
| `corvus_buggy_unwrap_cross_user.cfg`      | `BUGGY_UNWRAP_CROSS_USER`       | `UnwrapOwnerOnly`        | violation | 82 | 4 |
| `corvus_buggy_auth_binding_mutate.cfg`    | `BUGGY_AUTH_BINDING_MUTATE`     | `SessionUserImmutable`   | violation | 85 | 5 |
| `corvus_buggy_admin_without_proc_cap.cfg` | `BUGGY_ADMIN_WITHOUT_PROC_CAP`  | `AdminRequiresProcCap`   | violation | 83 | 5 |
| `corvus_buggy_elevate_without_console.cfg`| `BUGGY_ELEVATE_WITHOUT_CONSOLE` | `HostownerRequiresConsole` | violation | 105 | 4 |
| `corvus_buggy_transfer_rebind.cfg`        | `BUGGY_TRANSFER_REBIND`         | `SessionUserImmutable`   | violation | 83 | 5 |
| `corvus_buggy_identity_cached_on_fid.cfg` | `BUGGY_IDENTITY_CACHED_ON_FID`  | `ConnOpIdentityIsKernelTruth` | violation | 17372 | 9 |
| `corvus_buggy_dead_proc_stale.cfg`        | `BUGGY_DEAD_PROC_STALE`         | `ConnOpPeerWasLive`      | violation | 25819 | 9 |
| `corvus_buggy_post_without_marker.cfg`    | `BUGGY_POST_WITHOUT_MARKER`     | `ServicePosterEverMarked` | violation | 79 | 4 |

The session identity model uses (creation_proc, bound_user) as the
immutable pair, with owner_proc as a separate field that mutates on
SessionTransfer. This separation lets SessionUserImmutable catch BOTH
in-place mutation (BuggyAuthBindingMutate) AND mutation-during-transfer
(BuggyTransferRebind) by checking the immutable pair has a matching
origin record, regardless of which Proc currently owns the session
Spoor.

Spec actions ↔ impl mapping (impl filled in at P5-corvus-bringup):

| Spec action | Source location (target) | Notes |
|---|---|---|
| `MarkConsoleAttached(p)` | `kernel/proc.c::proc_mark_console_attached` (as-built; landed P5-hostowner-a), called from `kernel/joey.c::joey_thunk` | One-way set of `PROC_FLAG_CONSOLE_ATTACHED` (`proc_flags` bit 3). At v1.0 joey marks itself — the console-login chain root; P5-login extends the chain to per-user shells. `rfork` never propagates the bit (`proc_alloc` zeroes `proc_flags`; `rfork_internal` does not copy it), so it is conferred ONLY by an explicit call — the impl form of "console_attached grows solely via MarkConsoleAttached." `proc_is_console_attached` is the fail-closed query. |
| `MarkMayPost(p)` | `kernel/proc.c::proc_mark_may_post_service` (as-built; landed P5-corvus-srv-impl-a2), called from `kernel/syscall.c::sys_spawn_with_fds_thunk` when `SPAWN_PERM_MAY_POST_SERVICE` was set (b3a) | One-way set of `PROC_FLAG_MAY_POST_SERVICE` (`proc_flags` bit 4) — same one-way-marker discipline as `MarkConsoleAttached` (never cleared, never `rfork`-propagated). P5-corvus-srv-impl-b3a added `SYS_SPAWN_WITH_PERMS` as the race-free production path: joey spawns `/sbin/corvus` with `T_SPAWN_PERM_MAY_POST_SERVICE`; the kernel applies the bit inside the spawn thunk BEFORE `exec_setup`, so the child's first user-mode instruction observes the final `proc_flags`. The gate at the public entry is `proc_is_console_attached(parent)` — only joey can confer it. `proc_may_post_service` is the fail-closed query. |
| `AuthSuccess(p, u)` | `usr/corvus/src/main.rs::handle_auth` (as-built) | AUTH verb (verb_id=1). Argon2id → KEK → unwrap hybrid keypair → session token mint + bind to peer Proc identity. Spec models the resulting session record; in-RAM secret discipline (C-1/C-2/C-5) is runtime, not state-machine. |
| `SessionClose(p)` | `usr/corvus/src/main.rs::handle_session_close` (as-built) + Proc-exit cleanup path | SESSION_CLOSE verb (verb_id=3) or Spoor-close-driven cleanup. Clears in-RAM secrets. |
| `SessionTransfer(src, dst)` | `usr/corvus/src/transport/spoor_peer.rs::on_peer_change` | Triggered when the kernel reports a new peer Proc identity on /srv/corvus/'s Spoor (9P RIGHT_TRANSFER). MUST copy bound_user from existing session; MUST NOT take user from request fields. |
| `AdminElevate(p)` | `usr/corvus/src/verbs/admin.rs::handle_admin_elevate` | ADMIN_ELEVATE verb (verb_id=7). Reads /srv/corvus/peer/proc for console-attachment bit; argon2id system passphrase; on success grants CapHostowner via kernel cap-bump syscall. |
| `Unwrap(p, d)` | `usr/corvus/src/main.rs::handle_unwrap` (as-built; landed P5-corvus-bringup-d) | UNWRAP verb (verb_id=4). Reads session.bound_user, the dataset-ownership table, compares; refuses `PermissionDenied` on mismatch (`NotFound` if the dataset is unknown). The C-7 gate fires before any crypto. WRAP (verb_id=10) is the inverse and shares the gate. |
| `AdminVerb(p)` | `usr/corvus/src/verbs/admin.rs::dispatch_admin_verb` | USER_CREATE / USER_DELETE / ROTATE_KEY (verb_id=5,6,9). Reads peer Proc cap set via kernel; refuses without CapHostowner. NO session.bound_user check. |
| `BuggyUnwrapCrossUser` | (none — bug class statically prevented by `assert!(session.bound_user == owner)` in unwrap.rs) | Impl-side: the equality check is a single condition; bug shapes are short-circuit, wrong-direction, or wrong-fields. Code review + audit catches; spec models the consequence. |
| `BuggyAuthBindingMutate` | (none — bug class prevented by struct's immutable bound_user field) | Impl-side: Session struct's bound_user is `final` / non-`mut`; bug requires changing the API surface. |
| `BuggyAdminWithoutProcCap` | (none — bug class prevented by `kernel.has_cap(peer_pid, CapHostowner)` gate) | Same shape as BuggyUnwrapCrossUser: single check; bug shapes are missing-check or wrong-cap. |
| `BuggyElevateWithoutConsole` | (none — bug class prevented by `peer_console_bit?` precondition) | Same shape; bug = missing precondition. |
| `BuggyTransferRebind` | (none — bug class prevented by the SessionTransfer impl COPYING bound_user from src) | Critical impl discipline: the transfer path MUST take bound_user from the existing session by reference, not from any request-supplied field. |
| `PostService(p)` | `kernel/syscall.c::sys_post_service_for_proc` + `kernel/devsrv.c::srv_reserve`/`srv_commit` (as-built; landed P5-corvus-srv-impl-a2) | `SYS_POST_SERVICE` registers the caller as the `/srv/<name>` server. Gated on `proc_may_post_service` (spec precondition `p \in service_marked`). Reserve-then-commit two-phase so a failed `handle_alloc` rolls back (`srv_abort`). The kernel owns all transport (C-23). corvus's startup `SYS_POST_SERVICE("corvus")` call lands at P5-corvus-srv-impl-b. |
| `ServiceTombstone` | `kernel/devsrv.c::srv_proc_exit_notify`, called by the poster's last live thread out on either exit path (`kernel/proc.c::proc_exit_last_out`; as-built since P5-corvus-srv-impl-a2, moved there by thread-model C5) | On poster exit the kernel flips the service `LIVE → TOMBSTONED`: the name stays reserved, re-postable only by a joey-marked Proc. Poster identity is held by value (`stripes`), so a reaped poster is no UAF. |
| `SrvBind(cn, p)` | `kernel/devsrv.c::srv_conn_open_for_proc` + `kernel/srvconn.c::srvconn_create` (kernel; landed P5-corvus-srv-impl-a3b) + `kernel/syscall.c::sys_srv_connect_handler` (production client-open path; landed P5-corvus-srv-impl-b2) | The kernel mints a fresh per-Proc connection (transport pair + dedicated synchronous `p9_client`) when Proc p opens `/srv/corvus`, stamping the peer identity. `SRV_CONN_PER_PROC_MAX = 1` enforces "one connection per LIVE connection per Proc" structurally; the cap is checked at `srv_conn_open_for_proc` entry and decremented in `handle_close`'s KOBJ_SRV arm — allowing reconnect after teardown. |
| `ConnTeardown(cn)` | `kernel/handle.c::handle_close` KOBJ_SRV arm + `kernel/srvconn.c::srvconn_teardown` (idempotent LIVE→TORN; landed across P5-corvus-srv-impl-a3a/a3b/b2) | A client closes its KObj_Srv handle → `handle_close` runs the KOBJ_SRV close-time dispatch → `srvconn_teardown` flips state LIVE→TORN under both channel locks, sets EOF on both rings, wakes pollers + accept_rendez. The per-Proc `srv_conn_count` decrements via the magic discriminator BEFORE `handle_release_obj` (the last unref can clobber the magic). After teardown the same Proc may open a fresh connection (`SrvBind` re-fires). F5 close (P5-corvus-srv-impl audit): the corvus.tla model gained a `connections_history` parallel APPEND-ONLY variable so the post-hoc identity invariant `ConnOpIdentityIsKernelTruth` stays sound across reconnects — the live `connections` set shrinks on teardown; the history set retains every binding ever minted for the invariant check. |
| `SrvAccept(cn)` | `kernel/syscall.c::sys_srv_accept_handler` (kernel; landed P5-corvus-srv-impl-a3b) + `usr/corvus/src/main.rs::srv_server_loop` (corvus accept loop; landed P5-corvus-srv-impl-b3b) | corvus accepts a kernel-bound connection; it never mints transport itself. The b3b accept loop polls `[listener, conns...]`; on listener-readiness it calls `t_srv_accept(listener)` (gets a `KObj_Spoor` connection endpoint) then `t_srv_peer(handle)` (gets the `TSrvPeerInfo` 24-byte by-value identity snapshot). |
| `SrvPeerOp(cn)` | `usr/corvus/src/main.rs::Conn::peer` (captured at accept time; landed P5-corvus-srv-impl-b3b) — per-request re-resolution lands when an identity-gated verb is added (admin verbs at P5-hostowner-b) | At b3b corvus captures the kernel-stamped peer identity at accept time and stores it on the per-Conn record by value. None of v1.0's five verbs (AUTH / USER_CREATE / UNWRAP / WRAP / SESSION_CLOSE) gate on peer identity (they gate on the session's bound_user, set at AUTH). When admin verbs land at P5-hostowner-b (ADMIN_ELEVATE / USER_CREATE-as-admin), each one will re-call `t_srv_peer(conn.handle)` per request to read the LIVE `caps` field (the immutable identity fields stay by-value; only `caps` + `alive` need a kernel-truth re-read). The C-22 discipline — "never cache peer identity for gating; always re-read fresh" — is structurally enforced when those verbs land. |
| `ProcExit(p)` | `kernel/proc.c` Proc-exit path (as-built) + P5-corvus-srv-impl-a connection teardown | A peer Proc exits; `SYS_SRV_PEER` thereafter fail-closes for that connection until teardown. |
| `BuggyIdentityCachedOnFid(cn1, cn2)` | (none — bug class prevented by corvus calling `SYS_SRV_PEER(cn)` per request rather than caching peer identity on fid state) | The bug: corvus credits an op on one connection to another connection's peer. Caught by `ConnOpIdentityIsKernelTruth`. |
| `BuggyDeadProcStale(cn)` | (none — bug class prevented by `SYS_SRV_PEER`'s dead-Proc guard, which reads `caps` live under the process-table lock and fail-closes for an exited peer) | The bug: `SYS_SRV_PEER` returns an exited peer's stale identity. Caught by `ConnOpPeerWasLive`. |
| `BuggyPostWithoutMarker(p)` | (none — bug class prevented by the `proc_may_post_service` gate in `sys_post_service_for_proc`, the first check before any registry mutation) | The bug: `SYS_POST_SERVICE` skips the post-gate, letting an unmarked Proc claim `/srv/corvus` and impersonate the key agent. Caught by `ServicePosterEverMarked`. |

Spec invariants ↔ impl enforcement:

| Spec invariant | Source enforcement |
|---|---|
| `SessionUserImmutable` (C-3) | Session struct's bound_user is non-mut after construction. SessionTransfer copies the field, never accepts an override. |
| `UnwrapOwnerOnly` (C-7) | The comparison of `session.bound_user` against the dataset-ownership table in `main.rs::handle_unwrap` and `handle_wrap` — C-7-gated, fires before any crypto. Landed P5-corvus-bringup-d. |
| `AdminRequiresProcCap` (C-11 Proc-cap path) | The single check `kernel.peer_has_cap(CapHostowner)` in dispatch_admin_verb. |
| `HostownerRequiresConsole` (§5.5) | The single check `peer_proc.console_attached?` in handle_admin_elevate. Combined with the kernel-side discipline that console_attached is never propagatable across rfork. |
| `ConnOpIdentityIsKernelTruth` (C-22) | corvus calls `SYS_SRV_PEER(connection_handle)` per request; the kernel returns the connection's bind-time-stamped peer. corvus never sources peer identity from the client nor caches it on fid state. |
| `ConnOpPeerWasLive` (C-22) | `SYS_SRV_PEER`'s dead-Proc guard — an exited / zombie / reaped peer yields a fail-closed result, so no op is authorized against a dead peer. |
| `ConnTransportKernelOwned` (C-23) | `SYS_POST_SERVICE`: the kernel creates and owns every `/srv/corvus` connection's transport; corvus only accepts kernel-bound connections. `KObj_Srv` (handles.tla) keeps the transport out of any handle table. |
| `ServicePosterEverMarked` (§6.1 post-gate) | `sys_post_service_for_proc` calls `proc_may_post_service` before any registry mutation; the bit is one-way + never `rfork`-propagated, so a tombstoned name is re-postable only by a joey-marked Proc — no malicious rebind race on corvus restart. Landed P5-corvus-srv-impl-a2. |

References:
- `docs/CORVUS-DESIGN.md` — full design + invariant numbering.
- `docs/STRATUM-API-V1.md` — bilateral contract with Stratum (A3
  corvus-validated UNWRAP wire is the wire used by Spec UNWRAP).
- `docs/ARCHITECTURE.md §15` — capabilities + CAP_HOSTOWNER addition.

## sched_ctxsw.tla — P5-el1h-kernel (uniform-EL1h kernel model)

Status: **invariant I-21 pinned.** Models the relationship between a
CPU's live SPSel and the execution mode the running thread requires.
The constant `DUAL_MODE` selects the kernel model: `FALSE` = Model 1
(uniform EL1h — the fix), `TRUE` = Model 2 (the pre-P5 EL1t/EL1h
dual-mode bug). `CtxSwitchModeConsistent` (`cpu_mode =
thread_mode[mode_running]`) holds by construction under Model 1;
`BuggyModeSwitch` violates it under Model 2 — the executable
counterexample for the secondary-CPU `msr SP_EL0` crash.

| Spec action | Impl target | Notes |
|---|---|---|
| `Init` (all `el1h`) | `arch/arm64/start.S` `_real_start`/`secondary_entry` | Boot asserts `SPSel=1`, sets `SP_EL1` = kernel stack. |
| `ModePreempt` / `ModeReturn` | `arch/arm64/vectors.S` `KERNEL_ENTRY` / `KERNEL_EXIT` | Exception entry/exit; EL1h→EL1h for a kernel-mode exception. |
| `ModeSwitch(next)` | `arch/arm64/context.S` `cpu_switch_context` | One SP bank (`SP_EL1`); no SPSel to mis-restore. |
| `BuggyModeSwitch(next)` | (none — bug class statically eliminated) | The pre-P5 `cpu_switch_context` carried SP not SPSel; the uniform-EL1h model removes the second mode entirely. |
| `CtxSwitchModeConsistent` | runtime: `test_smp.exception_stack_smoke` asserts `SPSel==1` | ARCH §28 I-21. |

cfgs: `sched_ctxsw.cfg` (`DUAL_MODE=FALSE`) clean; `sched_ctxsw_buggy.cfg`
(`DUAL_MODE=TRUE`) expected-violation. Companion sibling module to
`scheduler.tla` (the `pipe.tla` / `corvus.tla` precedent). See
`docs/reference/67-el1h-kernel.md`.

The model is single-CPU: it captures the *essence* of the bug (a switch
retargeting the CPU across a thread-mode boundary) as the sound
abstraction of the cross-CPU work-stealing case.

## tsleep.tla — P5-tsleep (deadline-bounded Rendez sleep)

Status: **landed at P5-tsleep, restated at C8b (per-CPU timer bases).** Models `tsleep` — `sleep` plus a
deadline — and the three-way wake race it introduces: the condition,
`wakeup`, and the timer (`sched_tick` expiring the head of its CPU's timer
base). A focused sibling of `scheduler.tla`, on the `sched_ctxsw.tla` /
`pipe.tla` precedent: `scheduler.tla` already proves the check-then-
sleep atomicity for `sleep` (and `tsleep`'s no-deadline path *is*
`sleep`), so `tsleep.tla` models only the new surface — the deadline.

State universe: one waiter, one Rendez, one deadline (`Rendez` is
single-waiter by construction, so one sleeper exercises the whole race;
`MaxSleeps` bounds the spurious-wakeup re-sleep loop). One base is modelled.
`Commit` is blocked by a tick holding the Rendez lock and not by one holding
only the base's, since the owner may be on another CPU by then. The correct
configuration never reaches that freedom (a tick in `"base"` means the entry
is linked, so the owner has not left); `BUGGY_UNLINK_EARLY` does. CONSTANTS: `HAS_DEADLINE` (FALSE = the no-deadline
path), `BUGGY_OWNER_KEEPS`, `BUGGY_CLEAR_FIRST`, `BUGGY_UNLINK_EARLY`,
`BUGGY_TIMEOUT_STALE`, `BUGGY_RECHECK_ORDER`.

| Config | Flags | Checked | Result | Distinct |
|---|---|---|---|---|
| `tsleep.cfg`                     | all FALSE, `HAS_DEADLINE`  | `Invariants` | clean (depth 15) | 106 |
| `tsleep_nodeadline.cfg`          | `HAS_DEADLINE=FALSE`       | `Invariants` | clean (depth 12) | 24 |
| `tsleep_liveness.cfg`            | all FALSE, `Spec_Live`     | `Invariants` + `TsleepTerminates` | clean | 73 |
| `tsleep_buggy_owner_keeps.cfg`   | `BUGGY_OWNER_KEEPS`        | `NoStaleTimerEntry` | violation (4 states) | 19 |
| `tsleep_buggy_clear_first.cfg`   | `BUGGY_CLEAR_FIRST`        | `TimerEntryHasRendez` | violation (4 states) | 21 |
| `tsleep_buggy_unlink_early.cfg`  | `BUGGY_UNLINK_EARLY`       | `RendezOutlivesTick` | violation (7 states) | 52 |
| `tsleep_buggy_double_wake.cfg`   | `BUGGY_TIMEOUT_STALE`      | `NoDoubleWake` | violation (7 states) | 41 |
| `tsleep_buggy_recheck_order.cfg` | `BUGGY_RECHECK_ORDER`      | `TimeoutSound` | violation (4 states) | 36 |
| `tsleep_buggy_wedge.cfg`         | `HAS_DEADLINE=FALSE`, `Spec_Live` | `TsleepTerminates` | violation (stutter) | 17 |

Spec action ↔ impl mapping:

| Spec action | Source location | Notes |
|---|---|---|
| `Commit` | `kernel/sched.c::tsleep_common()` loop body | The cond-first-then-deadline evaluation + the enqueue (`timer_base_link` + `r->waiter` + `SLEEPING`). Both first entry and every resume. Under `r->lock`, so not while the tick holds it. |
| `Wakeup` | `kernel/sched.c::wakeup()` → `wake_rendez_waiter(…, false)` | `r->lock` alone. The entry stays; `pc` goes to `woken`. `ready()` comes behind the lock: `woken` lasts as long as it likes. |
| `TickPick` | `kernel/sched.c::timer_base_expire()` | Under the base's lock: the first expired entry not `on_cpu`, and its `rendez_blocked_on`. The model has no `on_cpu`: it may pick any expired entry, a superset. |
| `TickLock` | `kernel/sched.c::timer_base_expire()` | Takes `r->lock`, then `timer_base_unlink`, and drops the base's lock. In `"rlock"` the model holds nothing of the base either: with the mark clear, `OwnerLeave` runs. |
| `TickLetGo` | `kernel/sched.c::timer_base_expire()`, not its `own` base | Another CPU than the base's own finds `r->lock` held: the entry stays, for a later look. |
| `TickFire` | `kernel/sched.c::timer_base_expire()` → `wake_rendez_waiter(…, true)` | The `state==SLEEPING && r->waiter==t` re-check, the wake on a hit, under `r->lock` alone, which is dropped then, before `ready()`. On a stale entry, nothing. |
| `OwnerLeave` | `kernel/sched.c::tsleep_common()` resume path | `timer_base_leave`, then the clear of `rendez_blocked_on`. A set mark takes the base's lock, so a tick holding it blocks this; a clear mark takes no lock. |
| `SetCond` / `AdvanceTime` | the producer's cond mutation / the monotonic counter | Environment actions — not kernel code. |
| `BUGGY_OWNER_KEEPS` | (none — every way out of `tsleep_common` is off the base, and an extinction at the exit says so) | |
| `BUGGY_CLEAR_FIRST` | (none — `timer_base_leave` precedes the clear) | The tick extincts on a linked entry with no rendez. |
| `BUGGY_UNLINK_EARLY` | (none — `timer_base_expire` unlinks under `r->lock`) | The mark-clear path skips the base's lock, and `r->lock` is what stops it leaving. |
| `BUGGY_TIMEOUT_STALE` | (none — `timer_base_expire` re-checks `state==SLEEPING && r->waiter==t`) | The tick re-validates before waking. |
| `BUGGY_RECHECK_ORDER` | (none — `tsleep`'s loop checks `cond` before the timeout) | cond-first is success precedence. |

Spec invariant ↔ impl enforcement:

| Spec invariant | Source enforcement |
|---|---|
| `NoStaleTimerEntry` | `timer_base_leave` on the resume path and the unlink in each undo arm. An entry exists from the commit to the owner's leaving; the extinction at `tsleep_common`'s exit checks it. |
| `TimerEntryHasRendez` | The owner clears `rendez_blocked_on` only after it is off the base. |
| `RendezOutlivesTick` | The unlink under `r->lock`: an owner that reads its mark clear takes `r->lock` before it can return, so the tick is done with `r` by then. |
| `NoDoubleWake` | The `r->waiter` single-consumer check + the tick's `state==SLEEPING` re-check: whichever waker fires first clears `r->waiter`, and a stale entry fires nothing. |
| `WokenSound` / `TimeoutSound` | `tsleep`'s resume re-checks `cond` first; only a false `cond` consults `sleep_timedout` / the deadline. Success precedence. |
| `SleepingHasWaiter` | `tsleep` sets `r->waiter` and `SLEEPING` together under `r->lock`. |
| `TsleepTerminates` (liveness) | The deadline + the periodic `timerwait_tick`: a hung producer (no `wakeup`, `cond` never true) still sees the wait end at the deadline. |

The spec's `Expired == HAS_DEADLINE /\ (timedout_flag \/ deadline_passed)`
lumps **two** impl mechanisms that `Commit` consults: `t->sleep_timedout`
(set by `timer_base_expire`, `TickFire`) and the synchronous
`timer_get_counter() >= deadline_cnt` read in `tsleep`'s loop (the entry
/ spurious-resume path — no dedicated spec action; modeled implicitly by
`AdvanceTime` + `Commit`). Both yield `TIMEDOUT` only with `cond` false,
so `TimeoutSound` covers both.

The tick is any CPU's: `timerwait_tick` for the base of its own CPU, and
`serve_late_peers` for one whose CPU let a deadline pass by over 2 ms.
Which one it is changes no step but `TickLetGo`.

Below the model's resolution, and argued in the code: `timer_base_expire` wakes
one thread per acquisition of the base's lock; each base has its own lock;
and a secondary with no armed tick links on cpu0's base.
Per-thread processing composes, so a one-sleeper model covers each.

cfgs run with `-deadlock`; `tsleep.tla`'s `Done` self-loop keeps a
legitimate terminal state from tripping the deadlock check. See
`vault/specs/spec-tsleep.md`.

## poll.tla — P5-poll-spec (spec landed); P5-poll-a (mechanism + SYS_POLL + devpipe poll); P5-poll-b (devsrv poll); the RE-ARM (2026-09-21)

Status: **spec landed at P5-poll-spec; the poll mechanism + `SYS_POLL`
+ `devpipe` poll landed at P5-poll-a; `devsrv` poll (connection
endpoint + KObj_Srv listener) landed at P5-poll-b; the re-arm loop +
the two-endpoint SrvConn poll landed 2026-09-21 (spec extended FIRST).**
Models `poll` — one thread waiting on N readiness sources whose state
lives behind N different locks. `scheduler.tla` already proves the
single-`Rendez` check-then-sleep atomicity and `tsleep.tla` the deadline
race; `poll.tla` models the surface neither covers — the cross-lock
`poll_waiter` hand-off, the register-then-observe discipline, and (since
2026-09-21) what happens AFTER a wake.

**What the 2026-09-21 extension changed, and why the old model could not
see the defect.** The module modeled readiness as a monotonic edge and a
flag as a verdict (`FlagImpliesReady`), and said a draining consumer was
"a separate concern outside one poll call". Neither holds in the code:
one hook list serves every poller of an object whatever each asked for,
and a competing reader can drain the bytes between the wake and the
poller's re-sample. The code's answer to an empty re-sample was to
RETURN 0 — so `poll(fd, 10 s)` reported a timeout after microseconds and
`poll(-1)` returned 0, which POSIX never permits. A monotonic model has
no state in which that happens, so the spec was green over it for the
module's whole life. `ready` is now a LEVEL (`MakeReady` / `Retract`),
`OtherEvent` walks a list for an event the poller did not ask about,
`seen` separates the SAMPLE from the FLAG, and the poller loops:
wake -> clear flags -> re-sample -> (nothing) -> sleep again against the
SAME deadline. `FlagImpliesReady` and `PollReturnsWhenReady` are retired
as false by design; `NoSpuriousZero` and `StableReadyReturns` replace
them.

Audit round 4 of the same day changed the re-arm itself and the spec
followed first. The pass is now a RE-REGISTRATION (`Rearm` takes every
hook off, `Resample` is the first scan's install-and-sample again),
because a Dev that chooses its list by state -- the console's episode
list -- stranded a hook that persisted across the loop (the list half is
`cons_poll.tla`'s `BUGGY_NO_REREGISTER`). And the loop owns DEATH and
STOP (`dying`, `stop_req`, `LoopCheck`, the two parks): `TSleepCommit`
keeps tsleep's real order -- cond, deadline, stop detour, die-check --
because that order is the bug; a set flag short-circuits both checks.

Audit round 5 F1 found the NOISE hazard, and round-6 S1 showed the sleep
backstop that first closed it was not enough: syscalls run IRQ-masked
(ARCH 8.11; 8.1 records why that is not the design), so a noise-driven
poll holds its CPU's interrupts for as long as the noise lasts, and any
unprivileged program can make the noise -- but a per-thread sleep bound
does not compose, because two masked pollers on one CPU each really sleep
and hand it back and forth (S1). The first fix (operator decision 2026-09-22, "point now, model next") was
the PREEMPTION POINT: each re-loop routed through `atpoint`, the code's
`sched_preempt_point`, which unmasked IRQs at a lock-free spot so the CPU
took its pending interrupts. **It lived for part of one day.** ARCH 8.12
made the whole syscall body interrupts-on, which is what the point was a
stopgap for, so `Point` / `atpoint` / `IrqLatencyBounded` /
`poll_buggy_no_point.cfg` and the entire `poll_cpu.tla` module are DELETED.
The CPU-level obligation is now `syscall_irqs.tla`'s `CpuGetsItsInterrupts`.

One measured fact from the point's era is kept because it corrected a claim
rather than a test: the `isb` in that window WIDENED it and did not
guarantee delivery -- a `noisb` sabotage PASSED while `nodaifclr` FAILED.

**What the #98 extension adds (2026-09-28, model-first; the mechanism
landed at NP-4c).** REMOTE fds (`Remote`, a subset of `Fds`): a socket or a pty whose
readiness lives in the server that holds it. A remote fd is sampled by a
SNAPSHOT the server answers at once (`SnapshotAnswer`), so every pass SETTLES
before its verdict (`MayDecide`); it is hooked only by `Arm`, when the call is
about to park, where the server's level-on-arrival evaluation is folded in as
a register-then-observe (a remote fd already ready flags its fresh hook). A
pass that returns whatever it finds -- timeout 0, the pass after TIMEDOUT, a
wake past the deadline -- hooks nothing (`ScanHooks`), and a first verdict
past the deadline returns 0 on the pass's own answers. Death during a settle
unwinds it (`SettleDeath`) and the sweep abandons the snapshots. Two new
properties: `NoFalseNotReady` (every fd a returned poll reports not ready was
not ready at some instant of the pass that decided; a ghost `pass_notready`
carries the instant) and `NoSnapshotOutlivesCall`. The server's side --
the arm's relay, the 1 s fail-safe, a server that hangs -- is
`net_poll.tla`'s. Every cfg but `poll_local.cfg` now polls one local fd
beside one remote one, which is why the clean counts grew.

**An arm that cannot be sent (NP-4a, 2026-09-28).** `ARM_MAY_FAIL` lets
`Arm` leave any subset of the remote fds unarmed -- the session's tags all
in use, its send ring full, no memory for the poll state -- and bounds the
park by a retry timer (`retry`) when any arm failed. An unarmed fd is left
unregistered in the model: in the code its hook may be on the list, but
nothing walks it for that fd's own readiness. The timer's expiry is
`RetryWake`, a wake with no flag and one of the poller's steps.
`NoMissedPoll` now also forbids sleeping, with no timer, on a ready fd the
park does not cover. Without `ARM_MAY_FAIL` a sleeping poller holds a hook
on every fd, so the new conjunct changes nothing there, and the five older
clean counts are unchanged. Two red cfgs pin the code's obligations: a park
any arm failed to cover gets the timer (`no_retry`), and the timer's expiry
is never the call's timeout -- tsleep returns TIMEDOUT for either, so the
clock decides (`retry_is_timeout`). `poll_armfail.cfg` polls one local fd
beside two remote ones, so one arm can fail while the other is sent;
TLC's coverage shows `Arm` and `RetryWake` taken there. The liveness side
was shown able to fail: `poll_armfail_liveness_notimeout.cfg` with
`BUGGY_NO_RETRY` and its invariants removed violates `StableReadyReturns`
(`StopRequest Register SnapshotAnswer EvaluateFirst Arm MakeReady
TSleepCommit StopResume TSleepCommit`, then stuttering).

State universe: one poller, N fds (`Fds`, of which `Remote` are remote), one
timeout, at most one stop request. CONSTANTS: `HAS_TIMEOUT` (FALSE =
poll(-1)), `Remote`, `BUGGY_CHECK_BEFORE_REGISTER`, `BUGGY_NO_WAKE`,
`BUGGY_LAZY_UNREGISTER`, `BUGGY_CLEAR_AFTER_SAMPLE`, `BUGGY_RETURN_ON_WAKE`,
`BUGGY_NO_LOOP_DIE_CHECK`, `BUGGY_NO_LOOP_STOP_CHECK`,
`BUGGY_VERDICT_BEFORE_SETTLE`, `BUGGY_SWEEP_LEAVES_SNAPSHOT`,
`ARM_MAY_FAIL` (not a bug: the kernel may be unable to send an arm),
`BUGGY_NO_RETRY`, `BUGGY_RETRY_IS_TIMEOUT`.
`specs/check-poll.sh` checks every cfg's verdict (buggy cfgs by the NAMED
property, with the counterexample's actions printed); `TLC_WORKERS=1` on a
shared host. Its temporal verdicts need SPEC-POLICY's documented TLC, which
names the violated property; an older build (2.19, Aug 2024) does not, and the
script accepts that wording only from a cfg that checks that one property.

| Config | Flags | Checked | Result | Distinct |
|---|---|---|---|---|
| `poll.cfg`                             | all FALSE, `HAS_TIMEOUT`      | `Invariants` | clean | 7156 |
| `poll_notimeout.cfg`                   | `HAS_TIMEOUT=FALSE`           | `Invariants` | clean | 2446 |
| `poll_liveness.cfg`                    | all FALSE, `Spec_Live`        | `Invariants` + `PollTerminates` + `StableReadyReturns` + `DeathTerminates` + `StopHonoured` + `CaughtTerminates` | clean | 7156 |
| `poll_liveness_notimeout.cfg`          | `HAS_TIMEOUT=FALSE`, `Spec_Live` | `Invariants` + `StableReadyReturns` + `DeathTerminates` + `StopHonoured` + `CaughtTerminates` | clean | 2446 |
| `poll_local.cfg`                       | `Remote = {}` (every fd local) | `Invariants` | clean | 6534 |
| `poll_buggy_check_before_register.cfg` | `BUGGY_CHECK_BEFORE_REGISTER` | `NoMissedPoll` | violation | — |
| `poll_buggy_no_wake.cfg`               | `BUGGY_NO_WAKE`               | `NoMissedPoll` | violation | — |
| `poll_buggy_lazy_unregister.cfg`       | `BUGGY_LAZY_UNREGISTER`       | `NoStaleHook`  | violation | — |
| `poll_buggy_clear_after_sample.cfg`    | `BUGGY_CLEAR_AFTER_SAMPLE`    | `NoMissedPoll` | violation | — |
| `poll_buggy_return_on_wake.cfg`        | `BUGGY_RETURN_ON_WAKE`        | `NoSpuriousZero` | violation | — |
| `poll_buggy_no_loop_die_check.cfg`     | `BUGGY_NO_LOOP_DIE_CHECK`, poll(-1), `Spec_Live` | `DeathTerminates` | violation | — |
| `poll_buggy_no_loop_stop_check.cfg`    | `BUGGY_NO_LOOP_STOP_CHECK`, poll(-1), `Spec_Live` | `StopHonoured` | violation | — |
| `poll_buggy_verdict_before_settle.cfg` | `BUGGY_VERDICT_BEFORE_SETTLE` | `NoFalseNotReady` | violation (`MakeReady MakeReady Register EvaluateFirst`: both fds ready, the local one decides, the socket goes unreported) | — |
| `poll_buggy_sweep_leaves_snapshot.cfg` | `BUGGY_SWEEP_LEAVES_SNAPSHOT` | `NoSnapshotOutlivesCall` | violation (`Register Die SettleDeath`) | — |
| `poll_armfail.cfg`                     | `ARM_MAY_FAIL`, `Fds = {f1, f2, f3}`, `Remote = {f2, f3}` | `Invariants` | clean | 77732 |
| `poll_armfail_liveness.cfg`            | `ARM_MAY_FAIL`, `Spec_Live` | `Invariants` + `PollTerminates` + `StableReadyReturns` + `DeathTerminates` + `StopHonoured` + `CaughtTerminates` | clean | 8640 |
| `poll_armfail_liveness_notimeout.cfg`  | `ARM_MAY_FAIL`, `HAS_TIMEOUT=FALSE`, `Spec_Live` | `Invariants` + `StableReadyReturns` + `DeathTerminates` + `StopHonoured` + `CaughtTerminates` | clean | 2642 |
| `poll_buggy_no_retry.cfg`              | `ARM_MAY_FAIL`, `BUGGY_NO_RETRY` | `NoMissedPoll` | violation (`Register SnapshotAnswer EvaluateFirst Arm TSleepCommit MakeReady`: the socket's arm is not sent, the park has no timer, and the socket readies) | — |
| `poll_buggy_no_loop_caught_check.cfg`  | `BUGGY_NO_LOOP_CAUGHT_CHECK`, poll(-1), `Spec_Live` | `CaughtTerminates` | violation (a stop, a note, then `MakeReady`/`Retract` noise keeps every `TSleepCommit` returning on a set flag: the park's caught arm is never reached and the loop has no check of its own) | — |
| `poll_buggy_caught_before_ready.cfg`   | `BUGGY_CAUGHT_BEFORE_READY` | `EintrNotOverReady` | violation (`MakeReady Register NotePost SnapshotAnswer EvaluateFirst`: the pass found the fd ready, and the note answered first) | — |
| `poll_buggy_deadline_before_caught.cfg` | `BUGGY_DEADLINE_BEFORE_CAUGHT` | `NoZeroOverCaught` | violation (`AdvanceTime Register SnapshotAnswer NotePost EvaluateFirst`: the deadline lapsed with the note pending, and the call returned 0) | — |
| `poll_buggy_retry_is_timeout.cfg`      | `ARM_MAY_FAIL`, `BUGGY_RETRY_IS_TIMEOUT` | `NoSpuriousZero` | violation (`Register SnapshotAnswer EvaluateFirst Arm TSleepCommit RetryWake FinalSample SnapshotAnswer EvaluateFinal`: the timer's expiry takes the final pass, and the call returns 0 before its deadline) | — |

Both liveness properties were shown able to FAIL before being trusted
(2026-09-21): deleting `EvaluateWake`'s explicit `Expired` test violates
`PollTerminates` (tsleep prefers a set flag to a passed deadline, so a
producer that never stops walking the list holds the poller past its
timeout); `BUGGY_NO_WAKE` under `poll_liveness_notimeout.cfg` violates
`StableReadyReturns`. The two round-4 properties fail the same way:
both buggy cfgs' lassos are a dying (resp. stopped) poller circling
armed -> woken -> rescanned -> armed while a producer walks a list in
every window, so no tsleep entry ever finds its flags clear. Bounding the
model to ONE stop request is load-bearing for `DeathTerminates`: with
unbounded stop/continue the environment can hold a dying thread in
tsleep's detour (its stop test precedes its die-check) -- a race the
debugger must win every time, owned by `debug_stop.tla`.

Spec action ↔ impl mapping:

| Spec action | Source location | Notes |
|---|---|---|
| `Register` | `kernel/poll.c::poll_scan_one` (first scan); `kernel/pipe.c::devpipe_poll`; `kernel/srvconn.c::srvconn_poll` (BOTH endpoints, selected by its `client` argument); `kernel/devsrv.c::svc_listener_poll` + `devsrv_poll` + `srv_handle_poll` | `dev->poll(spoor, events, pw)` for KObj_Spoor; `srv_handle_poll(obj, events, pw)` for KObj_Srv. Each installs the hook AND samples readiness in one locked step under the object's lock(s) (`r->lock` for pipe; `c2s.lock` + `s2c.lock` for SrvConn; `g_srv_registry.lock` for SrvService). |
| `EvaluateFirst` | `kernel/poll.c::sys_poll_for_proc` (the verdict after `poll_collect`) | Return on `ready_count > 0`, or on `poll_expired` -- the clock: always at timeout 0, else `now >= deadline`. |
| `TSleepCommit` | `kernel/poll.c::sys_poll_for_proc` (the `tsleep` on the poller's private rendez with `poll_cond_any_flagged`) | The flag scan + the sleep transition are atomic under the rendez lock; a set flag beats the deadline (tsleep.tla). |
| `Rearm` | `kernel/poll.c::poll_sweep`, at the end of every `poll_pass` | `poll_waiter_list_unregister` every hook; the pass's slots, `ready` flags included, are gone with its frame, and `sys_poll_for_proc_spoors` THEN does a `handle_put` of every ref (the RW-2 2C-F1 order). The next pass begins with clear hooks. |
| `LoopCheck` / `ParkDeath` / `StopResume` | `kernel/poll.c::sys_poll_for_proc` (the loop's `thread_die_pending` + `proc_stop_requested` -> `proc_stop_sleeper_park`) | With every hook off. `SLEEP_INTR` from the park is `ParkDeath`. |
| `Resample` / `FinalSample` | `kernel/poll.c::poll_pass` (the re-registering `poll_scan_one(..., expired ? NULL : &e->waiter, &e->snap)` loop), over what `poll_resolve_one` resolved for this pass | The first scan's install-and-sample again, and a fresh snapshot per remote fd. A pass that begins past the deadline -- timeout 0, or the pass after the park timed out -- passes a NULL hook (`ScanHooks`: sample-only). |
| `Die` / `StopRequest` waking a sleeper | `kernel/proc.c::proc_group_terminate`'s cascade; `proc_stop_wake_sleepers_locked` | Wake the private rendez; tsleep re-loops through `TSleepCommit`. |
| `NotePost` (ARCH 8.8.3) | `kernel/notes.c::notes_post` arms the caught latch (`notes_arm_caught_note_locked`); `kernel/proc.c::proc_caught_note_wake` wakes each thread's `rendez_blocked_on` except its `debug_rendez` | The wake re-loops tsleep exactly as `Die`'s does. The stop parks are skipped, so both ride the note out. |
| `TSleepCommit`'s caught branch | `kernel/sched.c::tsleep_common`'s caught arm (`caught_ok && !cond && thread_caught_note_unwinds`), reached through poll's `tsleep_noteintr` | Last in tsleep's order, after the die-check. `TSLEEP_NOTEINTR` goes straight to the sweep and returns `-T_E_INTR`: the thread holds the note's claim, so it never parks again in the call. |
| `CaughtNow` / `Eintr` in the three verdicts | `kernel/poll.c::poll_pass`: `thread_caught_note_unwinds(t)` between `ready_count > 0` and `poll_expired`; `sys_poll_sleep_for` asks it after a `TIMEDOUT` and at timeout 0 | Linux do_poll's order: readiness, then the signal, then the deadline (`EintrNotOverReady`, `NoZeroOverCaught`). Without it a producer that keeps a flag set keeps the poller from tsleep's arm (`CaughtTerminates`). |
| `EvaluateWake` | `kernel/poll.c::sys_poll_for_proc` (the same verdict, on every pass after a park) | Every tsleep return goes round (a flag is a hint; TIMEDOUT may be the retry timer's): unhook, die/stop checks, scan, settle, collect, then ready -> return, `poll_expired` -> return 0, else count a re-sleep (`g_poll_resleeps`), `sched_yield_hint`, arm and park again. (The noise backstop this row used to name is gone with the preemption point, ARCH 8.12.) |
| `SnapshotAnswer(f)` | the send: `poll_scan_one` -> `Dev.poll_snapshot` (`kernel/dev9p_poll.c::dev9p_poll_snapshot`); the answer: `dev9p_poll_snap_complete` (under `c->lock`, from the kthread's demux) | The answer writes the poller's `struct poll_snap` slot, stores `POLL_SNAP_ANSWERED` (RELEASE), and wakes the poller's rendez. `MayDecide` is `kernel/poll.c::poll_settle` (+ `poll_cond_settled`): no SENT or UNSENT slot; `poll_collect` then releases every snapshot (the `c->lock` barrier) before it reads one. |
| `Arm` | `kernel/poll.c::poll_arm_remote` -> `Dev.poll_arm` (`kernel/dev9p_poll.c::dev9p_poll_arm`) | Only when the call will park, after the verdict: the hook on the poll-state's list FIRST, then an arm on the wire (a covering one reused, else a union arm, linked only once its submit returned 0). Returns 0 when a shortage, a dead session or no memory left the fd uncovered. |
| `SettleDeath` | `kernel/poll.c::poll_settle` returns -1 on `TSLEEP_INTR` | The pass goes to its sweep, which releases every snapshot still out (`poll_release_snaps`, the Tflush); the refs are dropped after the pass. |
| `RetryWake` | `kernel/poll.c::sys_poll_for_proc`: a park `poll_arm_remote` did not cover sleeps to `min(deadline, now + POLL_ARM_RETRY_NS)` (10 ms), counted in `g_poll_arm_retries` | On TIMEDOUT the clock decides: before the call's deadline the loop goes round like any wake (`retry_is_timeout`'s obligation). |
| `MakeReady(f)` | devpipe: `kernel/pipe.c::devpipe_close` + `devpipe_read` (drain) + `devpipe_write` (append). srvconn: EVERY ring mutation and the teardown — `srvconn_client_send` / `_send_frame` / `_send_blocking` (c2s fill), `srvconn_server_send` / `_send_blocking` (s2c fill), `srvconn_client_recv` (s2c drain), `srvconn_server_recv` / `_recv_blocking` (c2s drain), `srvconn_io_nonblock` (all four), `srvconn_teardown`. devsrv listener: `kernel/devsrv.c::srv_conn_open_for_proc` (push) + `srv_proc_exit_notify` (tombstone) + `srv_registry_reset`. | Every readiness site calls `poll_waiter_list_wake` AFTER releasing the object lock it mutated under. For a SrvConn the one list carries four edges for two endpoints, so each walk is `MakeReady` for some pollers and `OtherEvent` for the rest. |
| `OtherEvent(f)` | the same walks, seen from a poller that asked about something else | Until 2026-09-21 only the c2s-fill edge and the teardown walked the SrvConn list: a client poller was never woken by its reply, and a nonblocking server polling POLLOUT was never woken by a blocking client drain. |
| `Retract(f)` | any competing consumer: a second reader of the pipe / the connection | No walk. |
| `Timeout` | `kernel/sched.c::tsleep` deadline (landed, P5-tsleep) | poll's timeout IS a `tsleep` deadline. |
| `NoStaleHook` / `NoSnapshotOutlivesCall` (the sweep) | `kernel/poll.c::poll_pass` (the `sweep:` label -> `poll_sweep`: `poll_release_snaps`, then every hook off its list) | Every way out of a pass goes through the sweep, for the slots stand in its frame; the release is idempotent over a pass that already did it. |
| the fourteen `BUGGY_*` | (none) | The disciplines the impl upholds: register-then-observe in every `.poll`; a walk at every readiness site; the unconditional sweep; clear-THEN-sample (a hook goes back on clear); sleep again on an empty re-sample; the loop's own die-check and stop park; and, from NP-4, settle every snapshot before deciding, abandon every unanswered one at the sweep, bound a park any arm failed to cover by the retry timer, and never take that timer's expiry for the call's timeout; and, from ARCH 8.8.3, ask for a caught note in every pass that found nothing, after the readiness and before the deadline. |

cfgs run with `-deadlock`; `poll.tla`'s `Done` self-loop keeps a
legitimate terminal state from tripping the deadlock check. See
ARCH §23.3.

**The walk's Walk/Reach split (2026-10-28, the poll chunk; operator vote 12).**
`MakeReady` no longer flags the hook in the same step: `Walk(f)` records that a
walk OWES the listed hook a reach (`owed`), `Reach(f)` sets the flag and wakes
(weak fairness). NoMissedPoll / HookedReadyIsFlagged accept an owed hook; new
invariant OwedIsListed; the re-arm's unhook clears what walks owed. Buggy cfgs
`walk_drops_owed` -> NoMissedPoll, `walk_stalls` -> StableReadyReturns. Walk <->
the producer's wake call; Reach <-> the batch of `poll_walk` that reaches the
hook. The batching itself is `poll_walk.tla`'s. Clean counts re-pinned in the
vault note from the 2026-10-27 run (poll 22276, poll_armfail 461108, ...);
check-poll.sh does not pin them.

## poll_due.tla -- readiness that falls due (2026-12-25, `dec-2026-12-25-pollable-waits`)

Status: **TLC all cfgs as claimed (2026-12-25), written after the mechanism.** One
poller, two objects, a clock. An object is ready at a time that nobody announces, so
`.poll` names it and the park ends there. No kernel test has run in a guest yet.

| Spec | Code |
|---|---|
| `Ask(o)` (sample, hook and time in one step) | `pci_irq_ready_locked` under `rendez.lock` (from `kobj_irq_poll`); `proc_seat_poll` under `g_proc_table_lock`; both call `poll_waiter_due` |
| the same for an account | `account_poll`: the hook, then the sample under the tree lock, then the time, which is 10 ms after the last read and so only moves later (SHARED-MEMORY-ACCOUNTING 18) |
| a last pass names no time | `poll_waiter_due` with a NULL `pw` |
| `Begin` (hooks off, times cleared) | `poll_sweep` at the end of the pass before and `slots_init` at the start of this one, in `kernel/poll.c`; then `poll_expired` |
| `Park` / `ParkEnd` | `poll_park.due_ns`, the first time a pass was named (`slots_init` clears it), and the two comparisons before `tsleep_noteintr` in `poll_pass` |
| `WakeClock` goes round | the loop: whatever `tsleep` returned, the next pass samples |
| `Deliver`, `Move` to an earlier time (a walk) | `kobj_irq_wake` after a dispatch; `seat_moved_locked` |
| `Move` to a later time (no walk) | the retry arm of `pci_irq_complete`; SEAT_RENEW in `proc_seat_op` |
| `Drop` (no walk) | COMPLETE that re-arms; a seat phase that ends |

| Config | Checked | Result | Distinct |
|---|---|---|---|
| `poll_due.cfg` (DEADLINE = 3) | safety | clean | 166168 |
| `poll_due_notimeout.cfg` (poll(-1)) | safety | clean | 208609 |
| `poll_due_liveness.cfg` | safety + `TimedReturns` + `DueReturns` | clean | 166168 |
| `poll_due_liveness_notimeout.cfg` | safety + `DueReturns` | clean | 208609 |
| `poll_due_clock_wakes.cfg` | `ClockNeverHelps` | red on purpose | -- |
| `poll_due_buggy_ignored.cfg` / `_ignored_live.cfg` | `NoMissedDue` / `DueReturns` | violation | -- |
| `poll_due_buggy_is_timeout.cfg` | `NoSpuriousZero` | violation | -- |
| `poll_due_buggy_no_walk_earlier.cfg` | `NoMissedDue` | violation | -- |
| `poll_due_buggy_replaces.cfg` | `DeadlineKept` | violation | -- |
| `poll_due_buggy_last.cfg` | `NoMissedDue` | violation | -- |
| `poll_due_buggy_kept.cfg` | `ParkIsAhead` | violation | -- |

The first version had every move of a time walk the list, as `poll.h` said. The code
does not walk for a later one, and the model shows that it need not.

## poll_walk.tla — the poll chunk P-a/P-b (operator vote 12, 2026-10-27; spec-first)

Status: **spec landed 49c3e034b; mechanism 73fc51435; TLC all cfgs as claimed
(2026-10-27).** One list, hooks churning with no fairness, two producers walking
in batches of K behind stack bookmarks.

| Spec | Code |
|---|---|
| `Batch(w)` (one hold, up to K hooks, park behind the last) | `poll_walk` in `kernel/poll.c`: `POLL_WAKE_BATCH`, the park behind `last`, the resume from `mark->next` + `poll_list_unlink` |
| `Register(k)` (push at the head) | `poll_waiter_list_register` |
| `Unregister(k)` | `poll_waiter_list_unregister` (O(1), both neighbour checks) |
| a walk stepping over another's bookmark | the `POLL_MARK_MAGIC` skip in `poll_walk` |
| Covered / NoStray / MarkIffParked / WalkEnds | runtime: `poll.wake_reaches_every_hook_in_batches`, `wake_batches_owe_only_older_hooks`, `wake_steps_over_another_walks_bookmark`, `wake_bookmark_alone_reads_empty` |

Buggy cfgs: `tail_insert` -> WalkEnds, `tail_insert_stray` -> NoStray,
`resume_skips` -> Covered, `mark_ends` -> Covered. Each test above was shown red
under a code sabotage on cc82c1d17 (S1, S2b, S3, S4).

## poll_owed.tla — the poll chunk P-c/P-d (operator vote 13, 2026-10-27; spec-first)

Status: **spec landed ea54736c8; mechanism dfa2fe372 + e9aeccb4f; console
episode 8d18a87cd; TLC all cfgs as claimed.** Walks owed under
`g_proc_table_lock` (IRQSAVE; it is also what keeps a Proc alive).

| Spec | Code |
|---|---|
| `Acquire(h)` / `Release(h)` | `proc_table_lock_acquire` / `proc_table_lock_release` -- the ONLY path to the lock; the holder in `g_proc_table_holder`; a mismatched release extincts |
| `Event(h, o)` (owe once) | `proc_wake_or_owe` -> `poll_owe` at the six `child_waiters` sites, `notes_post` (+ re-enqueue callers) and `cons_episode_wake_all` |
| Release's pop + bookmark at the head, under the lock | `poll_owed_begin` inside `proc_table_lock_release` |
| `Batch(h)` after the drop | `poll_waiter_list_wake_from` |
| `Unlink(o)` (cancel) | `poll_owed_cancel` in `proc_unlink_child` / `proc_test_unlink` |
| `Free(o)` (wait for no bookmark) | `proc_free`: extinction on a chained record, then `poll_waiter_list_await_unmarked` (yields the CPU: audit F1) |

Buggy cfgs: `skip_drain` -> ChainDrained, `skip_drain_live` -> OwedReached,
`no_cancel` / `free_no_wait` / `begin_after_unlock` -> NoUAF, `owe_joins_walk` ->
OwedCovered, `drain_all` -> DrainEnds. Runtime: `poll.owed_walk_runs_at_the_table_release`,
`owed_records_chain_once_and_cancel`, `owed_walk_owes_only_hooks_behind_the_bookmark`,
`notes_post_under_the_table_lock_owes_its_walk`, `reap_cancels_the_walks_owed_to_a_proc`,
`cons_episode_walks_owed_under_the_table_lock` -- each shown red under sabotage.
The model's drainer has weak fairness; the same-CPU starvation of a preempted
drainer by a never-preempted waiter is below it (runtime:
`poll.await_yields_to_a_drainer_on_its_cpu`).

## poll_defer.tla — the poll chunk P-e (operator vote 13; spec-first)

Status: **spec landed 543dacebf, fairness fixed f6f49c134 (the outermost release
strongly fair); mechanism 96f259231 (+ d1a0bf094 build fix, 71402f7f6, cc82c1d17);
TLC all cfgs as claimed.** Walks deferred past a deferring lock: a 9P client's
`c->lock`, and `g_dev9p_poll_lock` around it.

| Spec | Code |
|---|---|
| `Lock(h)` / `Unlock(h)` (depth; the outermost drains) | `client_lock` / `client_unlock`, `dpl_lock` / `dpl_unlock` -> `poll_defer_enter` / `poll_defer_exit` |
| `Event(h, o)` (test-and-set under the list lock; tryget) | `poll_wake_deferred` |
| `Pop(h)` (unchain + clear + bookmark, one hold) + `Batch(h)` + put | the drain in `poll_defer_exit` |
| `Close(h, o)` | `p9_client_close` -> the srvconn transport's close (teardown + `srvconn_unref` under `c->lock`) |
| REF owners (`Get` / `Put`) | srvconn (`srvconn_defer_tryget` / `srvconn_unref`), pipe ring (`pipe_defer_tryget` / `pipe_ring_unref`) |
| WAIT owners (`Detach` + `Free`) | `loom_free` after its abandon loop, `p9_client_destroy`, `p9_loopback_destroy`, `p9_mq_loopback_destroy` -> `poll_deferred_await` |

Buggy cfgs: `no_get` / `put_at_pop` / `free_ignores_chain` / `split_pop` ->
NoUAF, `split_owe` -> OneChain, `drain_inner` -> NoWalkUnderLock, `skip_drain` ->
ChainDrained, `skip_drain_live` -> OwedReached, `skip_drain_free` -> FreeEnds,
`owe_joins_walk` -> OwedCovered. Runtime: `poll.deferred_walk_runs_at_the_outermost_release`,
`deferred_ref_owner_holds_a_ref_across_the_walk`, `deferred_walks_a_dying_owner_at_once`,
`deferred_await_waits_out_an_owed_walk`, `srvconn_send_under_a_client_lock_owes_its_walk`,
`srvconn_close_under_a_client_lock_outlives_its_walks`,
`pipe_hangup_under_a_client_lock_owes_its_walk`, `await_yields_to_a_drainer_on_its_cpu`,
`9p_client.transport_walk_runs_after_the_client_lock` -- each shown red under
sabotage. `dpl_lock`'s deferral has no dedicated test.

## cons_poll.tla — P7-LS-8a (the pollable-console deferred poll-wake; spec-first re-enabled)

**Poll chunk note (2026-10-28, P-d):** the episode's four list walks are now
owed under the process table lock (`proc_wake_or_owe`) and run at
`proc_console_sak_from`'s release -- on the console manager, before its relay --
so `Begin`'s atomic Begin + WalkBoth still abstracts the code. No change to this
module.

Status: **spec landed at LS-8 scripture; the mechanism lands at LS-8a
(source map filled then).** Models the LS-8a DEFERRED poll-wake: the
console RX IRQ cannot walk the non-IRQ-safe `poll_waiter_list` (a plain
non-irqsave lock + a nested `wakeup`), so it sets `poll_wake_pending`
under `g_cons.lock` and wakes the `console_mgr` kthread, which drains the
flag and walks the hook list in *process* context (Linux's tty
`flush_to_ldisc` model). `poll.tla` owns the poller-side
register-then-observe + the N-fd fan; `cons_poll.tla` adds the SECOND
register-then-observe the relay introduces — the mgr's own sleep on
`poll_wake_pending` must be register-then-observe
(`sleep(&mgr_rendez, cons_mgr_pending)`), or a flag set as the mgr heads
back to sleep is lost. I-9 across the IRQ→mgr→hook-list chain.

State universe: one poller, one console, one console_mgr, one benign
extra mgr waker (`SpuriousWake`, capped once — the Ctrl-C/SAK path that
puts the mgr in the "awake, about to re-sleep" state where the relay race
opens). CONSTANT: `BUGGY_MGR_LOST_WAKE` (the mgr's go-to-sleep as a
hand-rolled check-then-sleep instead of register-then-observe).

| Config | Flags | Checked | Result | Distinct |
|---|---|---|---|---|
| `cons_poll.cfg`                 | all FALSE                   | `Invariants` | clean | 125 |
| `cons_poll_liveness.cfg`        | `Spec_Live`, all FALSE      | `PollerEventuallyServed` | clean | 125 |
| `cons_poll_buggy_lost_wake.cfg` | `BUGGY_MGR_LOST_WAKE`       | `NoMissedConsPoll` | violation | — |
| `cons_poll_buggy_no_reregister.cfg` | `BUGGY_NO_REREGISTER`   | `NoMissedConsPoll` | violation (Begin, Register frozen -> E, End, re-sample, re-sleep on E, a key relayed to P) | — |
| `cons_poll_buggy_no_reregister_cadence.cfg` | `BUGGY_NO_REREGISTER` | `NoSecretCadence` | violation (a pre-SAK poller left on P gets a pass per secret keystroke) | — |

**2026-09-21 (B-0 audit round 4, F1): the episode and the re-arm.** The module now models IM-1's second hook list
(`episode_poll_list`, chosen by state at REGISTER time), one episode (`Begin`/`End` walk both lists; a frozen caller
samples no readiness), secret keystrokes (`SecretKey`), and the poll RE-ARM (`PollerEvaluate`: a flag is a hint, an
empty re-sample sleeps again). The re-arm must RE-REGISTER on every pass -- `sys_poll_for_proc` unregisters and
re-registers each hook, so a Dev re-chooses its list for the state it samples; the two buggy cfgs are the as-built
d5c58d76 sample-only re-arm, which strands a poller on the episode list (liveness) and leaves a pre-SAK poller where
every secret keystroke's relay reaches it (`NoSecretCadence`, the privacy half). `FlagImpliesReady` is gone: since the
re-arm a flag is a hint by design; `DoneSound` carries what it protected.

Spec action ↔ impl mapping: **filled at LS-8a** — the intended map is
`kernel/cons.c::cons_rx_input` = `DataArrives`; `console_mgr_main` =
`MgrDrainWalk` + the register-then-observe `MgrSleep`; the `.poll` impl on
devcons/devdev = `PollerRegister`; `poll_waiter_list_wake` from the mgr =
the walk inside `MgrDrainWalk`; the `g_cons_mgr_rendez` non-poll wakers
(Ctrl-C/SAK) = `SpuriousWake`. The `BUGGY_MGR_LOST_WAKE` counterexample is
the durable regression for the mgr-relay register-then-observe.

cfgs run with `-deadlock`; the `Done` self-loop keeps the legitimate
terminal state from tripping the deadlock check (the lost-wake stuck state
is PRE-terminal, so it is still caught). See ARCH §23.5.1 + I-9.

## torpor.tla — the wake and the record's lifetime (thread-model C8)

Replaces the `futex.tla` the 2026-05-23 suspension dropped; the overhaul's plan names it.
`death_wake.tla` still covers the death-wake interaction (I-9 generalized).

| Spec | Code |
|---|---|
| `WaitLink` | `sys_torpor_wait_for_proc`: the under-lock load, `torpor_append_locked` |
| `SleepRead`, `SleepCommit` | `tsleep_noteintr` on the waiter's rendez with `torpor_cond_awoken`: the rendez's lock from the cond through registering |
| `Deadline`, `CaughtNote` | `timerwait_tick`; tsleep's caught arm, which asks the cond first |
| `Stop`, `Resume` | `proc_stop_wake_sleepers_locked`'s rendez wake and the stop detour: on no rendez, still linked |
| `Unlink`, `Leave` | the bucket lock's second hold in WAIT, then the wait for `wake_held` |
| `WakeMark` | `sys_torpor_wake_for_proc`'s walk with `torpor_mark_awoken` |
| `WakeUnlock`, `WakeDeliver` | the lock's release, then `wakeup` and the clear of `wake_held`; the interrupts of the batch go out behind the last clear |
| `NoUseAfterFree` | `wake_held`; a record's frame outlives the batch |
| `CountHonest` | `torpor_mark_awoken`'s answer is the count; tsleep's cond-first order |
| `OldestFirst` | the tail append and the walk from the head |
| `NoStranded` | the walk goes on past a mark that did not count |
| `NoLostWake` | the compare and the link are one hold |
| `MarkedSleeperIsHeld` | the mark takes the rendez's lock; `torpor.mark_takes_the_rendez_lock` stops a waiter in that window |

Buggy cfgs: `no_wait`, `lifo`, `count_any`, `eintr_any`, `unlocked_check`, `stop_at_mark`, `unlocked_mark`, each
with the invariant it breaks in the module's header. What it does not model: two buckets, since a lock per bucket
changes nothing a single bucket's order depends on; and the hash. A stop or a caught note that
wakes a waiter before a mark reaches it lands in the code as an uncounted OK, which the model
reaches only through `Deadline`: the same state and the same count.

## torpor_key.tla — what a futex word is, in memory that spaces share (B-4)

| Spec | Code |
|---|---|
| `Key` with KEY = "id" | `torpor_key_of`, `burrow_futex_key` |
| `mem[a]`, `nextId` | `Burrow.futex_id`, from a counter in `burrow_futex_id_set` |
| `open` | the waterhole's one handle reference, dropped by `devwaterhole_fd_close`; the payer's for `BURROW_TYPE_ANON_SHARED` |
| `Map`, `Unmap` | `burrow_map_waterhole`, a fork's `clone_one_vma`; `burrow_unmap_in`, `vma_detach_range_in` |
| `Swept` | the dual count (I-7) |
| `KeyIsTheWord` | `torpor.key_is_the_shared_memory`, `torpor.key_across_a_fork`, `torpor.key_is_the_address_space` |
| `Counted` | no reference in `struct torpor_waiter`; `torpor.sleeper_keeps_no_memory` |

`specs/check-torpor.sh` runs both modules.

## notes.tla — DROPPED (2026-05-23 spec-to-code suspension)

Never written. The kernel notes substrate (Phase 6, sub-chunk 13a) is
prose-validated: design + N-1..N-5 invariants in ARCH §7.6.1-§7.6.8, the
4-round 13a audit, and the `notes.*` test suite (I-19).

## pty.tla — PTY design pass (the master/slave data path + signal routing; model-first)

Spec-first RE-ENABLED for I-20 (the PTY design pass, 2026-07-17;
`docs/PTY-DESIGN.md`). `pty.tla` models the master/slave DATA path (the byte
rings + cooking + the signal-routing seam + teardown) — the design-altitude
model that pinned the votes. The *signal-routing* half is realized by the
PTY-1 kernel seam (the pts registry + `SYS_TTY_SIGNAL` → ct_sid → fg_pgid — a
server can never name a pgrp, the I-1/I-22 bound); the *data-path* half is
realized by the userspace `ptyfs` (`usr/ptyfs/src/server.rs`, PTY-2a rings +
PTY-2b ldisc — the table below). The `pty_*` buggy cfgs (`signal_wrong_pgrp`
/ `signal_also_byte` / `lost_teardown_byte` / `double_stop`) each fire their
exact invariant; clean + `pty_liveness` GREEN.
NOTE: LS-8's *single-console* line discipline does NOT ride this — its
load-bearing invariant is I-9's deferred poll-wake (`cons_poll.tla`), not I-20.

| Spec action | Code site (as-built, PTY-2a/2b — userspace `ptyfs`) | Invariant pinned |
|---|---|---|
| `CookData` (a non-signal input byte becomes ring data) | `server.rs::Ptys::master_write` — the per-byte input cook (ICRNL → ISIG → ICANON assembly/flush \| raw push into `m2s`) | `RingConserved` (`SignalXorByte`'s data leg): every consumed non-signal byte is ring data on the raw arm; the cooked arm's assembly and its dispositions sit above the model (`spec-pty`). |
| `CookSignal` (an ISIG control char raises, is NOT a byte) | `server.rs::Ptys::master_write` — the ISIG arm (collect the class into `p.sigs`, `continue` = never enqueued, never echoed); raised by `h_write`'s master arm via the pts-scoped `t_tty_signal` | `SignalXorByte`: signal XOR data per consumed byte (the `signal_also_byte` counterexample). `SignalToFgOnly` rides the kernel seam (the server names only `(pts_id, class)`). |
| `SlaveWrite` (the slave produces output toward the master) | `server.rs::Ptys::slave_send` over `slave_write` — the ONLCR output cook into `s2m` (pair-atomic expansion; back-pressure short count) | ring conservation on the output direction. After `CloseMaster` the code refuses the write (`EIO`), as the model's `~mClosed` guard does. |
| `SlaveDrain` / `MasterDrain` (a reader drains its ring) | `server.rs::Ptys::slave_read` / `master_read` → `ring_drain` (Data while non-empty **regardless of the peer's closure** = drain-then-EOF) | `TeardownDrainsThenEof` (the `lost_teardown_byte` counterexample): a byte in the ring is delivered before EOF. |
| `SlaveSleep` / `MasterSleep` (a reader parks on empty-but-open) | `server.rs::Conn::h_read` — `RecvOutcome::WouldBlock` → a `PendingRead` parks (`Disp::Deferred`); `Conn::poll_reads` at the serve-loop top re-drains + delivers the held `Rread` | `NoStuckMasterReader`/`SlaveCanRead` (the I-9 family): ptyfs is single-threaded, a ring fills only via a serviced frame, so every parked read is re-checked before the loop parks. |
| `CloseMaster` / `CloseSlave` (an endpoint fully closes) | `server.rs::Conn::close_endpoint` at every opened-endpoint drop (`fid_clunk` / `fid_set` / `teardown` / `drop_all_fids` — a dying emulator connection IS carrier loss); `ring_drain`'s `other_open == 0` arm returns `Eof` only on an EMPTY ring | drain-then-EOF as above. The `CloseMaster` → `tty:hup` raise (PTY-2d): `open_dec` reports the `n_master` 1→0 edge and `close_endpoint` raises `TTY_SIG_HUP` before the unref. `HupAtMostOnce` is BY CONSTRUCTION — exactly one master fd per pts can ever exist (mint-only; no walk resolves a master path; 9P forbids walking FROM an opened fid; a walk to an existing newfid is rejected), so the edge fires at most once per pts lifetime. |

## pressure.tla -- who is told that a level of memory pressure has changed (2026-12-25)

Status: **written beside the mechanism (SHARED-MEMORY-ACCOUNTING 18) and run whole, last on 2026-12-30.** One limit with its
three levels, one or two who charge, refund and are refused, a poller, another program that only asks, and the teller. The pool
has a second count, of what caches give back, in the same word.

| Spec | Code |
|---|---|
| `Move` / `Look` / `Cross` / `Done` | `charge` or `account_refund`: the count, `pressure_rose` or `pressure_fell`, `pressure_cross`, `pressure_deliver` |
| `Take` / `Judge` / `Fall` | `pressure_judge` under the tree lock, for an account (`judge`) and for the pool (`capacity_judge`) |
| `Again` | the end of `pressure_judge`: `pressure_moved` with the count read once more |
| `Taken` | `pressure_less_spare` of the word, which the mover has from its own step (`pool_take`, `pool_uncharge`, `capacity_spare_moved`) and a judgement from one load (`counted`) |
| `Late` | no code: the wrong order of `BUGGY_READS_FIRST`, a look by a word that was read before the own step |
| `Shift` | `capacity_spare_moved` (`spare_settle_locked` in `kernel/burrow.c`): an image's first user, or its last |
| `Cache` | `alloc_user_cache_page`, and `free_pages` of a `PG_SPARE` page: both halves in one step |
| `Refuse` / `Refused` | `refused` in `kernel/account.c`: the count, then `pressure_tell`; `Done` is the `pressure_deliver` after it |
| `Drop` / `Decide` | the end of `look`, `account_tree_unlock` and its `pressure_deliver`; then `account_poll`'s answer, with `poll_waiter_due` as `timed` |
| `Register` | `pressure_watch`, before `look` in `account_poll` |
| `Check` / `Clear` / `Walk` | `pressure_teller_main` |

| Config | Checked | Result | Distinct |
|---|---|---|---|
| `pressure.cfg` | `TypeOk`, `NothingMissed`, `Rested` | clean | 3393219 |
| `pressure_beside.cfg` | the same | clean | 2154388 |
| `pressure_levels.cfg` | the same | clean | 3798612 |
| `pressure_reached.cfg` | `Reached` | red on purpose | -- |
| `pressure_one_look_buggy.cfg` | `NothingMissed` | violation | -- |
| `pressure_clears_late_buggy.cfg` | `NothingMissed` | violation | -- |
| `pressure_looks_first_buggy.cfg` | `NothingMissed` | violation | -- |
| `pressure_quiet_judge_buggy.cfg` | `NothingMissed` | violation | -- |
| `pressure_blind_clear_buggy.cfg` | `NothingMissed` | violation | -- |
| `pressure_tells_first_buggy.cfg` | `NothingMissed` | violation | -- |
| `pressure_no_due_buggy.cfg` | `NothingMissed` | violation | -- |
| `pressure_spare.cfg` | `TypeOk`, `NothingMissed`, `Rested` | clean | 41357217 |
| `pressure_spare_quiet_buggy.cfg` | `NothingMissed` | violation | -- |
| `pressure_reads_first_buggy.cfg` | `NothingMissed` | violation | -- |

Until 2026-12-30 the two counts were two words, and `Lessen`, `Both`, `JudgeLess`, `Reread` and `Cached` were the loads and
steps between them. `BUGGY_QUIET_LAST`, a page refunded first and counted off after the look, went with them: it has no code to be wrong in.

`specs/check-pressure.sh` checks every verdict, and `pool_counts.tla`'s with them.

## pool_counts.tla -- what the pool's two counts say while pages come and go (2026-12-30)

Status: **written before the change, and run whole on 2026-12-30.** The pool, two whose pages come and go, and one who was refused and asks
whether a give-back can help. `NotRefused`: nobody is told no who had room without the spare pages all the while.
`NoMoreThanThereIs`: a look never promises a page too many.

| Spec | Code |
|---|---|
| `Program` | `pool_take` and `pool_uncharge` for a program |
| `Image` | `capacity_spare_moved` |
| `Cache` | the same two for a page with `PG_SPARE`, both halves of `g_user_pool` in one step |
| `Taken` | `capacity_pool_taken`, for `look` in `kernel/account.c` and for `give_back_helps` |
| `Ask` | `give_back_helps`: asked once |
| `Second` / `Again` | no code since 2026-12-30: the other word, and the question again behind the give-backs under way (`BUGGY_TWO_WORDS`) |

| Config | Checked | Result | Distinct |
|---|---|---|---|
| `pool_counts.cfg` | `TypeOk`, `NotRefused`, `NoMoreThanThereIs` | clean | 652 |
| `pool_counts_reached.cfg` | `Reached` | red on purpose | -- |
| `pool_counts_reached_no.cfg` | `ReachedNo` | red on purpose | -- |
| `pool_counts_refused_buggy.cfg` | `NotRefused` | violation | -- |
| `pool_counts_look_buggy.cfg` | `NoMoreThanThereIs` | violation | -- |

## pty_read.tla -- whose line it is when a job reads the terminal (2026-12-25, `dec-2026-12-25-background-read`)

Status: **changed after the two audits of 2026-12-25 (the wait for room, `fg` and the resume in two steps each, the second
question under the lock) and not run since**; an explicit-state search of the same actions agrees with every row below; before that TLC had all cfgs as claimed, written before the mechanism (PTY-DESIGN 4.2). A server with
one queue, a shell, a job with one reader.

| Spec | Code |
|---|---|
| `Ask` | `pts_reader_of` under `g_pts_lock`, from `dev9p_read` and `dev9p_read_tty` |
| `Decide` / `StopSelf` | the two halves of `proc_job_read_behind`'s hold of the table lock: `pts_reader_of` again, then the fan of `tty:ttin` |
| `Send` / `Mark` | `client_stop_came`, asked in the hold that builds and pushes (`client_await_frame_locked` with `stop_ends`): a stop pending, then `job_continued` |
| `Push` / `Answer` | the read with `P9_DATA_NOWAIT` in `dev9p_read_tty`; ptyfs's answer to it |
| `WaitEnds` | `poll_readable` in `kernel/poll.c`: ready, hung up, or `Thread.job_continued` |
| `Begin` / `End` | `proc_job_resume_one_locked`: `job_continued` on every thread, then the stop lifted, then every sleeper woken |
| a stopped thread does not `Ask` | `proc_stop_sleeper_park` at the top of `dev9p_read_tty`'s loop and at the end of `proc_job_read_behind` |
| `HeldAnswer` (only under `BUGGY_WAITS_AT_SERVER`) | what ptyfs's `poll_reads` did with a read that waited |

| Config | Checked | Result | Distinct |
|---|---|---|---|
| `pty_read.cfg` | `TypeOk`, `NoTheft`, `FrontRuns` | clean | 8289 |
| `pty_read_liveness.cfg` | safety + `BehindStops` + `JobReads` | clean | 8289 |
| `pty_read_window.cfg` | `Window` | red on purpose | -- |
| `pty_read_buggy_waits_at_server.cfg` | `NoTheft` | violation | -- |
| `pty_read_buggy_asks_once.cfg` | `NoTheft` | violation | -- |
| `pty_read_buggy_no_wake_on_cont.cfg` | `BehindStops` | violation | -- |
| `pty_read_buggy_sends_late.cfg` | `NoTheft` | violation | -- |
| `pty_read_buggy_old_verdict.cfg` | `FrontRuns` | violation | -- |
| `pty_read_buggy_lifts_first.cfg` | `NoTheft` | violation | -- |

`specs/check-pty-read.sh` checks every verdict.

## pty_stop.tla — PTY-1f (the job-control stop OWNERSHIP; the debug_stop.tla sibling, LANDED)

A focused SIBLING of `debug_stop.tla` (NOT an extension — `debug_stop`'s cfgs
are the landed debug-park gate, and the job stop reuses that park machinery
unchanged; the `sched_oncpu`/`loom_multishot` sibling precedent). Models the
STOP-OWNERSHIP algebra `pty.tla` abstracts: two INDEPENDENT owners (job +
debug) on one park, each resume clearing ONLY its own owner, composed with
the death path. **Landed model-first + TLC-green BEFORE the PTY-1f impl**; the
sites below are as-built. The park PREDICATE fan-out + the elected-reader
role release (the `debug_stop.tla` / 8c-3 domain) are OUT of this module's
scope (its SCOPE block), audited at PTY-1g against real code.

| cfg | knob(s) | invariant / property | outcome | distinct |
|---|---|---|---|---|
| `pty_stop.cfg` | both knobs FALSE | `StopCompatI39` (Invariant) | clean | — |
| `pty_stop_liveness.cfg` | both FALSE + `Fairness` | `DeathWinsOverJobStop` (`gflag ~> grpDead`) | clean | — |
| `pty_stop_buggy_double_stop.cfg` | `BUGGY_DOUBLE_STOP` | `StopCompatI39` | violation | — |
| `pty_stop_buggy_death_blocked.cfg` | `BUGGY_DEATH_BLOCKED` | `DeathWinsOverJobStop` | violation | — |

| Spec action | Code site (as-built, PTY-1f) | Invariant pinned |
|---|---|---|
| `StopJob` (the uncaught-default job stop takes effect; the abstract stop) | `kernel/proc.c::proc_job_stop_one_locked` (set `job_stop_req` RELEASE + `stop_report` + `proc_stop_wake_cascade_locked` + the parent `child_waiters` wake), driven by `proc_job_stop_pgrp` (the `SYS_TTY_SIGNAL` TSTP fan; the catchability gate `proc_tty_would_stop_locked` + the orphaned-group discard are the reachability filters, OUT of the model's scope) | the job owner is INDEPENDENT of the debug owner (`stopOwners ∪ {"job"}`). The `~gflag` guard: `proc_job_stop_one_locked` refuses a Proc whose `group_exit_msg` is set, under `g_proc_table_lock` (the terminate CAS's lock), so a dying Proc takes no stop and latches no stop report; one latched before the kill is not reported either, since the wait's report arm skips a dying child (DEBUG-FS-DESIGN 5g; `proc.dying_takes_no_stop`, `proc.wait_pid_for_report_not_reap`). |
| `StopDebug` (the debugger stop entry, I-39) | `kernel/proc.c::proc_debug_stop_deliver` (set `debug_stop_req` RELEASE + the shared `proc_stop_wake_cascade_locked`) | the debug owner is INDEPENDENT (`∪ {"debug"}`). The `~gflag` guard: `proc_debug_stop_deliver` refuses a dying Proc the same way and returns false (`proc.dying_takes_no_stop`). |
| `ResumeJob` (SIGCONT — clears ONLY "job") | `kernel/proc.c::proc_job_resume_one_locked` (clear `job_stop_req` RELEASE-before-walk + `cont_report_pending` + the `debug_rendez` wake walk), driven by `proc_job_cont_pgrp` (`SYS_TTY_CONT` / the F8 teardown fan / the orphan-rule cont) | `StopCompatI39`: a job resume NEVER clears the debug owner. `BUGGY_DOUBLE_STOP` = a job resume clears ALL owners (a tty:cont running a debugger-stopped thread). |
| `ResumeDebug` (the debug stop's OWN resume — clears ONLY "debug") | `kernel/proc.c::proc_debug_resume` (clear `debug_stop_req` only; `job_stop_req` untouched) | `StopCompatI39` twin: a debug resume never clears the job owner. |
| the park PREDICATE (`stopOwners = {} ⇒ proceed`) | `kernel/proc.c::proc_stop_requested` (the `debug\|job` disjunction) read at `el0_return_stop_check` / `stop_park_wake_cond`, and by way of `thread_stop_requested` (which a thread with `stop_held` is not asked by: `debug_stop.tla`'s `flush`) at the `sleep`/`tsleep` detours / `client_stop_pending` / between two steps of `spoor_rw_user` — a woken thread re-parks while EITHER owner holds | both owners must clear to run (the per-owner clear realized). |
| `SetGflag` / `GroupDie` (death wins over the stop) | `kernel/proc.c::proc_group_terminate` (`group_exit_msg`) + every stop path's death check (the `el0_stop_park` loop top, and its re-check after the wake condition, which `debug_stop.tla` models as `NoEretIntoDeath`; the `sleep`/`tsleep` `thread_die_pending` bail; the recv-loop dying check) | `DeathWinsOverJobStop` (`gflag ~> grpDead`): a group-terminate reaps even a job-stopped group. `BUGGY_DEATH_BLOCKED` = `GroupDie` gated on `~stopped`. |

Pre-commit gate (`specs/check-pty.sh =pty_stop` and its siblings, or the whole
script): `pty_stop.cfg` + `pty_stop_liveness.cfg` clean GREEN + both
buggy cfgs confirmed, on any change to the stop-ownership protocol (the
`job_stop_req`/`debug_stop_req` flags, `proc_job_stop_one_locked` /
`proc_job_resume_one_locked` / `proc_debug_resume`, `proc_stop_requested`,
`thread_stop_requested` and whoever sets `Thread.stop_held`, or
the park-predicate fan-out sites). The elected-9P-reader release under a job
stop rides `debug_stop.tla` + the 8c-3 machinery (re-verified GREEN — the
reader-role + the job owner are below its abstraction).

## pty_stop_post.tla -- where a suspend's default stop is decided

The stop of a program that does not catch the suspend is applied by its poster,
which reads the threads' masks to decide. A queued default stop wakes nobody, so
whoever lets one out has to look for it: a wait with a mask of its own at its
start, the tail once that mask has gone back, and a disposition set to the
default. (Two more, both of a wait for notes, are `pty_stop_left.tla`'s.) The module
has one stop note; the kernel has two, `tty:susp` and `tty:ttin`, which take the same path,
each by its own name, and share the one stop (`pty_stop_pair.tla`).
`pty_stop.tla` says who HOLDS a stop; this module says that a stop which
was asked for is applied once, or waits behind a mask, and is never slept over by
a thread that lets it in.

| cfg | knob | property | outcome | distinct / generated |
|---|---|---|---|---|
| `pty_stop_post.cfg` | none | `TypeOK`, `NoStopSleptOver`, `OneStopForOneKey` | clean | 331084 / 1388001 |
| `pty_stop_post_buggy_ask_once.cfg` | `BUGGY_ASK_ONCE` | `NoStopSleptOver` | violation | -- |
| `pty_stop_post_buggy_ask_early.cfg` | `BUGGY_ASK_EARLY` | `NoStopSleptOver` | violation | -- |
| `pty_stop_post_buggy_stop_anyway.cfg` | `BUGGY_STOP_ANYWAY` | `OneStopForOneKey` | violation | -- |
| `pty_stop_post_buggy_look_blind.cfg` | `BUGGY_LOOK_BLIND` | `NoStopSleptOver` | violation | -- |
| `pty_stop_post_buggy_one_look.cfg` | `BUGGY_ONE_LOOK` | `NoStopSleptOver` | violation | -- |
| `pty_stop_post_buggy_reread_blind.cfg` | `BUGGY_REREAD_BLIND` | `NoStopSleptOver` | violation | -- |
| `pty_stop_post_reach_taken.cfg` | none | `NeverTaken`, red on purpose: the poster takes a note back | violation | -- |
| `pty_stop_post_reach_beaten.cfg` | none | `NeverBeaten`, red on purpose: a thread took it first | violation | -- |
| `pty_stop_post_reach_retaken.cfg` | none | `NeverRetaken`, red on purpose: a disposition change takes one | violation | -- |

| Spec action | Code site |
|---|---|
| `Swap` (the wait's mask goes in), `Look` (one look at the queue, then sleep) | `kernel/notes.c::notes_wait_mask_begin`, `notes_wait_suspend` |
| `LookTakes` (the look takes the stop itself, and the wait goes on) | `notes_wait_mask_begin`, for a call that does not go to its tail: behind a caught note, or in a Proc no table governs |
| `Block`, `OwnMask` (a wait under the thread's own mask; that mask changes) | any other sleep; `SYS_NOTE_MASK`, `rt_sigprocmask`, each returning through the tail |
| `TailTakes` (a thread takes one note a pass) | `kernel/notes.c::notes_tail_pass` (through `notes_deliver_tail`), `notes_stop_take_locked` |
| `Apply` (its stop, under the poster's lock) | `kernel/proc.c::proc_job_stop_self` |
| `TailHandler` | the delivery to a handler, and `SYS_NOTED`'s restore |
| `TailPut` (the own mask goes back, and the tail looks again), `TailReissues`, `Enter` | `notes_deliver_at_el0_return`, `notes_call_settle` |
| `Ready` (the wait ends for a reason of its own), `Unwound` (for another caught note) | a ready file or the deadline of `kernel/poll.c`'s sleep, `notes_wait_mask_end`; `-T_E_INTR`, which keeps the wait's mask for the tail |
| `Ask` (the first answer) | `kernel/proc.c::job_stop_cb`, the first `proc_tty_would_stop_locked` |
| `Post` | `job_stop_cb`, `notes_post` |
| `AskAgain` (the second answer, after the post) | `job_stop_cb`, the second `proc_tty_would_stop_locked` |
| `Take` (the note is taken back, and the stop is applied if there was one) | `job_stop_cb`, `notes_discard_name`, then `proc_job_stop_one_locked` |
| `SetRow`, `Scan`, `Retake` (the disposition changes, and a queued stop is applied by it) | the store, `notes_disposition_reread`, `proc_job_stop_queued` |

Posters are serialized by `g_proc_table_lock`, and `tty:*` notes have no other
poster: `notes_name_user_postable` refuses them. The model leaves out:

- a queue with no room, for which the code stops on the second answer alone
  (nothing was posted, so no thread can have taken it), and the orphan rule
  (`notes.susp_crosses_a_masked_wait`);
- a `tty:cont`, which drops a stop that is taken and not yet applied
  (`susp_stop_armed`, `pty_stop_pair.tla`; `notewait.poll_takes_a_stop_it_would_sleep_over`,
  `notes.a_disposition_lets_a_stop_out`);
- a fatal note, which goes before a stop (`pty_stop_left.tla`), and death itself;
- a look of the setter's own: the delivery of a one-shot handler is past its
  tail's look when it stores the row.

| Action | Test |
|---|---|
| `Swap`, `Look` in the poster's window | `notes.susp_crosses_a_masked_wait` (the wait's own start), `notewait.poll_a_stop_that_crossed_the_mask` (a sleeper, by poll and by suspend) |
| `LookTakes` | `notewait.poll_takes_a_stop_it_would_sleep_over` |
| `TailPut`, `TailReissues` | `notewait.the_own_mask_is_looked_with_too` |
| `Scan`, `Retake` | `notes.a_disposition_lets_a_stop_out`, `notewait.a_stop_let_out_reaches_a_sleeper`, `notewait.a_stop_let_out_by_its_own_handler` |

Pre-commit gate: `specs/check-pty.sh`, on any change to `job_stop_cb`, to
`proc_tty_would_stop_locked`, to `proc_job_stop_queued` and its caller
`notes_disposition_reread`, to the order of the mask and the look in
`notes_wait_mask_begin`, or to that of the mask's return and the passes in
`notes_deliver_at_el0_return`.

## pty_stop_left.tla -- a stop left beside a fatal note

A thread that lets a default stop and a fatal note in leaves the stop: stopped
first, the program would die only when somebody continues it. The death is not
decided by that, so the module asks what keeps the stop from being slept over when
the death does not come. The thread looks again when its mask changes; whoever takes
the fatal note, or puts a stop back, looks for others; and the tail looks ahead at a
handler's mask, since no look stands between a handler's entry and its first wait. That
mask goes in with the look, in one hold of the queue's lock.

| cfg | knob | property | outcome | distinct / generated |
|---|---|---|---|---|
| `pty_stop_left.cfg` | none | `TypeOK`, `NoStopSleptOver`, `ReadyAnswers`, `OneStopForOneKey` | clean | 609344 / 2395830 |
| `pty_stop_left_buggy_commit.cfg` | `BUGGY_COMMIT` | `ReadyAnswers` | violation | -- |
| `pty_stop_left_buggy_take_silent.cfg` | `BUGGY_TAKE_SILENT` | `NoStopSleptOver` | violation | -- |
| `pty_stop_left_buggy_put_silent.cfg` | `BUGGY_PUT_SILENT` | `NoStopSleptOver` | violation | -- |
| `pty_stop_left_buggy_any_thread.cfg` | `BUGGY_ANY_THREAD` | `NoStopSleptOver` | violation | -- |
| `pty_stop_left_buggy_enter_blind.cfg` | `BUGGY_ENTER_BLIND` | `NoStopSleptOver` | violation | -- |
| `pty_stop_left_buggy_mask_late.cfg` | `BUGGY_MASK_LATE` | `NoStopSleptOver` | violation | -- |
| `pty_stop_left_reach_left.cfg` | none | `NeverLeft`, red on purpose: a thread sleeps with both let in and queued | violation | -- |
| `pty_stop_left_reach_split.cfg` | none | `NeverSplit`, red on purpose: a look for others finds one thread with the stop alone beside one with both | violation | -- |

| Spec action | Code site |
|---|---|
| `Key` (both answers in one step), `Fatal` | `kernel/proc.c::job_stop_cb`; `notes_post` of a note whose default ends the program |
| `OwnMask`, `Block`, `Swap` | `SYS_NOTE_MASK`, `rt_sigprocmask`; any other sleep; `kernel/notes.c::notes_wait_mask_begin`, the mask going in |
| `Look` | `notes_wait_mask_begin`'s `notes_stop_take_locked` |
| `Ready`, `Sleep`, `Unwound` | the poll's ready file or deadline, then `notes_wait_mask_end`; its sleep; `-T_E_INTR`, which keeps the wait's mask for the tail |
| `Dies` | `kernel/notes.c::thread_die_pending`, in a sleep |
| `Take`, `Give`, `PutBack` | `notes_wait_on_queue`, both of its takes, and `kernel/devnotes.c::devnotes_read` (`notes_take_bares_a_stop_locked`); the copy to the program; `notes_wait_untake` |
| `Row` | `notes_disposition_reread` |
| `Owed` (the look for others, thread by thread) | `kernel/proc.c::proc_job_stop_queued`: `proc_tty_would_stop_locked` with `alone`, `notes_lets_a_fatal_in` |
| `Tail`, `HandlerTail` | `notes_tail_pass`, through `notes_deliver_tail` |
| `TailHandler` (a handler comes first, and its mask is asked) | `notes_row_handler_locked`'s mask, handed to `notes_stop_take_locked`; `notes_handler_mask_enter`, under the same hold of `q->lock`. `BUGGY_MASK_LATE` = that call after the unlock. |
| `HandlerReturns` | `SYS_NOTED`, `rt_sigreturn` |

The model leaves out:

- the poster's window, which is `pty_stop_post.tla`'s, and the order of the tail's
  legs, `tail_order.tla`'s;
- a fatal note that is one no more because its row changed. The change scans the
  queue afresh and asks for any stop in it, whatever row was changed
  (`notes.a_disposition_lets_a_stop_out`);
- a thread that has exited, or that an exec has doomed, and is still on its Proc's
  list. It looks at no note again, so nobody asks its mask
  (`notes.susp_crosses_a_masked_wait`, `notes.a_disposition_lets_a_stop_out`);
- a handler that hands its suspend back to the default. `SYS_NOTED(NDFLT)` asks for
  the fatal note first (`notes_dies_at_the_tail`;
  `notes.ndflt_dies_of_what_the_mask_lets_in`,
  `notewait.the_death_that_a_tail_would_find`);
- the park, a `tty:cont` and the orphan rule.

| Action | Test |
|---|---|
| `Look`, `Ready` | `notewait.poll_leaves_a_stop_for_a_death` |
| `Take`, `PutBack` | `notewait.who_bares_a_stop_looks_for_it`, `notewait.a_reader_and_a_late_take_look` |
| `Row`, `Owed` | `notes.a_disposition_lets_a_stop_out` |
| `TailHandler` | `notewait.a_fatal_note_goes_before_a_stop`, `notewait.the_handlers_mask_decides`, `notewait.a_peers_look_in_a_delivery` |

Pre-commit gate: `specs/check-pty.sh`, on any change to `notes_stop_take_locked`, to
what `notes_deliver_tail` hands it as the next mask, to where `notes_handler_mask_enter`
is called, to `proc_job_stop_queued` and its callers, or to `notes_wait_take`,
`notes_wait_untake` and `devnotes_read`.

---

## pty_stop_pair.tla -- two stop notes and a continue

A terminal stops a job by two notes, `tty:susp` and `tty:ttin`, which one mask bit
holds. A stop is decided at the post and may be applied later, by whoever lets the
note out, and a continue may come between. It leaves the note in the queue and takes
its mark. The module asks what the mark has to know when there are two notes: each
has its own, all that were taken at once are asked for theirs, and the stop carries
the name of the first that has one, in the order of the table of notes.

| cfg | knob | property | outcome | distinct / generated |
|---|---|---|---|---|
| `pty_stop_pair.cfg` | none | `TypeOK`, `NoStaleStop`, `NoStopLost`, `SuspendFirst`, `NoStopSleptOver` | clean | 134310 / 656080 |
| `pty_stop_pair_buggy_one_mark.cfg` | `BUGGY_ONE_MARK` | `NoStaleStop` | violation | -- |
| `pty_stop_pair_buggy_first.cfg` | `BUGGY_FIRST` | `NoStopLost` | violation | -- |
| `pty_stop_pair_buggy_last.cfg` | `BUGGY_LAST` | `SuspendFirst` | violation | -- |
| `pty_stop_pair_reach_both.cfg` | none | `NeverBoth`, red on purpose: both taken at once, neither overtaken | violation | -- |
| `pty_stop_pair_reach_half.cfg` | none | `NeverHalf`, red on purpose: both taken at once, one overtaken | violation | -- |

| Spec action | Code site |
|---|---|
| `Post` | `kernel/proc.c::job_stop_cb`, both answers in one step; the mark is `kernel/notes.c::notes_arm_susp_stop_locked`, in `notes_post` |
| `Cont` | `kernel/proc.c::proc_job_resume_one_locked`, which clears `susp_stop_armed` before it asks whether the Proc is stopped |
| `Look` | `kernel/notes.c::notes_stop_take_locked`, from `notes_deliver_tail` and from `notes_wait_mask_begin`; the delivery to a handler |
| `Apply`, `Applies` | `kernel/proc.c::proc_job_stop_self`, `proc_job_stop_self_locked` |
| `ToDefault` | `notes_disposition_reread`, `proc_job_stop_queued` |
| `Noted` | `SYS_NOTED`: `notes_noted_restore`, `notes_noted_default` |
| `SetMask`, `Sleep`, `Wake` | a mask of the thread's own or a call's; any sleep; its end, through the tail |

| Property | Test |
|---|---|
| `NoStaleStop` | `notes.a_cont_takes_back_its_own_stop` (the tail's two calls, a look for others, a handler's default; each note in the place of the other) |
| `NoStopLost`, `SuspendFirst` | `notes.two_stops_at_once_are_one` (the tail's two calls, the start of a wait, a look for others; both orders, with the first overtaken and not) |

The tail itself is `notewait.tail_stops_before_a_handler`, once with each note. The
model leaves out the poster's race (`pty_stop_post.tla`), a fatal note
(`pty_stop_left.tla`), the orphan rule, and a wait for notes that takes a stop note
for the program.

Pre-commit gate: `specs/check-pty.sh`, on any change to who sets or clears
`susp_stop_armed`, to `proc_job_stop_self` or `proc_job_stop_queued`, or to what
`notes_stop_take_locked` takes.

## loom.tla — Loom-1 (the SQ/CQ ring transport; spec-first re-enabled)

Status: **TLC-green; Loom-2a + Loom-2b + Loom-3 + Loom-4 (4a/4b/4c/4d) landed
(substrate + the pluggable-completion seam + the batch-enter core + the SQPOLL
transport-deadline substrate + the CQ wait-list + the SQPOLL poll-thread + the
focused SQPOLL audit close); the Loom-5 SPEC landed as two new focused modules
(`loom_multishot.tla` + `loom_order.tla`, documented below). *(Currency: the
Loom-5 IMPL + the whole Loom-6 arc subsequently LANDED -- the arc is COMPLETE
at 6d; see `docs/reference/107-loom.md`. No spec mechanism changed after
`d48a8da`.)* Loom-4d (the audit close) added NO
new spec mechanism -- the F1 borrow-guard `spoor_ref`, the F2 admittability park
cond, and the SA-2 `P9_PUMP_BUSY` yield are impl refinements WITHIN the `d48a8da`
CQ-waiter + Teardown model (the kthread is one `PostCqe` producer + the `Teardown`
actor); `loom.cfg` re-run clean (2429) + liveness (1457) + all 7 buggy cfgs violate
their target is the gate.** Models the
Loom submission / completion ring op-lifecycle and pins the two reserved ARCH §28
invariants — **I-29** (completion integrity: no-lost / no-double / no-stale) and
**I-30** (submit-time capability pin) — plus the docs/LOOM.md §6 soundness
obligations (ring TOCTOU, CQ back-pressure) and, since Loom-4, **I-9 on the CQ
wait-list** (the SQPOLL completion wait/wake). Spec-first is re-enabled for this
surface (docs/LOOM.md §7); TLC-green on `loom.cfg` gates every Loom impl
sub-chunk. The spec-action↔source mapping below is populated as Loom-2..6 land.
**Loom-3 added no new spec mechanism** (its `Consume` / `Dispatch` / `Reap` /
`Teardown` were already modeled). **Loom-4 DID** — the CQ-waiter actor
(`CqWaitRegister` / `CqWaitCommitOrSleep` + the `PostCqe` / `Teardown` wake) +
`CqFlagTracksCq` / `NoMissedCqWake` / `NoStrandedWaiter` / `CqWaiterReturns` + the
two `BUGGY_CQWAIT_*` cfgs, extended FIRST (docs/LOOM.md §8.6) before the impl.

Safety: TLC-clean at `Ops = {o1, o2}, CQ_CAP = 1, MAX_INFLIGHT = 2` — 2429 distinct states (Loom-4 CQ-waiter dimension).
Liveness: TLC-clean (`EventuallyCompletes` + `CqWaiterReturns`, `ALLOW_TEARDOWN = FALSE`) at the same universe — 1457 distinct states.

| Config | Flag | Invariant / Property | Result | Distinct |
|---|---|---|---|---|
| `loom.cfg`                              | all FALSE, teardown on        | `Invariants` (15)       | clean | 2429 |
| `loom_liveness.cfg`                     | Spec_Live, no teardown        | `EventuallyCompletes` + `CqWaiterReturns` | clean | 1457 |
| `loom_buggy_live_sqe_reread.cfg`        | `BUGGY_LIVE_SQE_REREAD`       | `ArgPinnedToSnapshot`   | violation | — |
| `loom_buggy_recheck_at_completion.cfg`  | `BUGGY_RECHECK_AT_COMPLETION` | `ObjPinnedToSnapshot`   | violation | — |
| `loom_buggy_double_post.cfg`            | `BUGGY_DOUBLE_POST`           | `NoDoubleCompletion`    | violation | — |
| `loom_buggy_lost_on_full.cfg`           | `BUGGY_LOST_ON_FULL_CQ`       | `CqNeverOverfull`       | violation | — |
| `loom_buggy_stale_after_teardown.cfg`   | `BUGGY_STALE_AFTER_TEARDOWN`  | `NoStaleCompletion`     | violation | — |
| `loom_buggy_cqwait_no_wake.cfg`         | `BUGGY_CQWAIT_NO_WAKE`        | `NoMissedCqWake`        | violation | — |
| `loom_buggy_cqwait_check_early.cfg`     | `BUGGY_CQWAIT_CHECK_EARLY`    | `NoMissedCqWake`        | violation | — |

| Spec action | Source location | Notes |
|---|---|---|
| `UserProduce` / `UserMutateSqe` | userspace side (native API at Loom-6); the kernel READ side is **Loom-3** `kernel/loom.c::loom_enter` (SQ-index consume from the kernel-private `sq_head`) | userspace fills / mutates an SQE slot in the shared Burrow and bumps the SQ tail; the mutate models a thread racing the kernel's ring read (loom_enter copies the SQE to kernel memory before acting). |
| `UserRegister` | **Loom-2a**: `kernel/loom.c::loom_register_handles` + `kernel/syscall.c::sys_loom_register_for_proc` (`SYS_LOOM_REGISTER` LOOM_REGISTER_HANDLES) | install / replace a registered-handle table slot (a clunk + reuse is a replace); the held `spoor_ref` + the rights snapshot are the I-30 pin SUBSTRATE. |
| `Consume` | **Loom-3**: `kernel/loom.c::loom_submit_one` (SQE consume in `loom_enter` / `SYS_LOOM_ENTER`) | the submit-time snapshot + pin: copy the SQE to a kernel `struct loom_sqe` (ring TOCTOU), validate (opcode / flags / handle_idx), resolve + rights-check the registered handle (RIGHT_WRITE for FSYNC — I-2 / I-6), take an independent `spoor_ref` (the pin), allocate a 9P tag via `p9_client_submit_async` (I-10 bound). |
| `Dispatch` | **Loom-3**: `kernel/loom.c::loom_build_fsync` (the `build` thunk) + `kernel/9p_client.c::p9_client_submit_async` | issue the 9P Tmsg on the pinned (client, fid) + the snapshot args. The async submit entry (Loom-2b) drives the per-opcode `build`; the op acts on the kernel snapshot, never re-reading the shared SQE (`ArgPinnedToSnapshot`). |
| `ReplyArrives` | **Loom-2b**: `kernel/9p_client.c::demux_frame_locked` (the async `on_complete != NULL` branch) → **Loom-3** `kernel/loom.c::loom_async_complete` | the #841 elected-reader demux fires the pluggable POST_CQE action (`on_complete` = `loom_async_complete`) instead of WAKE_RENDEZ (docs/LOOM.md §8.4); the reap-side reader is `p9_client_reader_pump_ready`, driven by the fan-in waiters (`loom_enter`, the SQPOLL kthread). `ReplyArrives`' weak fairness presumes a thread reads the reply; on a shared client the reader role can be another Proc's sync call, and `loom_role.tla` discharges the premise for the waiters' own pumps over every in-flight client. |
| `PostCqe` (+ the Loom-4 wake) | **Loom-2b** (the writer): `kernel/loom.c::loom_post_cqe`; **Loom-3** call site: `loom_async_complete` (async) + `loom_submit_one` (inline error/NOP CQEs); **Loom-4b** the wake: `loom_post_cqe` calls `poll_waiter_list_wake(&l->cq_waiters)` after publishing the CQE + releasing `l->lock` | write the `loom_cqe` (user_data + mapped result) into the CQ ring; back-pressure on a full CQ (`overflow` counter, never overwrite). The op never re-resolves the registered handle at completion (`ObjPinnedToSnapshot`). A successful post wakes the CQ wait-list (a refused full-CQ post does NOT — `CqWaitFlagSound`); the wake is below `l->lock` in the lock order + does not sleep, so it composes with the `c->lock` the async path holds (`CqFlagTracksCq` / `NoMissedCqWake`). |
| `Reap` | **Loom-3**: userspace CQ-head bump (native API at Loom-6) + the kernel container reclaim `kernel/loom.c::loom_reap_terminal` (run by `loom_enter` after the wait) | userspace consumes a CQE; permitted post-teardown for already-posted CQEs. The kernel gives terminal ops back to the ring's `op_free` in the hold that unlinks them, and releases their pins outside `l->lock`. |
| `Teardown` | **Loom-3**: `kernel/loom.c::loom_free` quiesce → `kernel/9p_client.c::p9_client_abandon_async` (the #845 Tflush-on-abandon, #898); the session-death CQ-waiter wake is realized at **Loom-4b** (`client_mark_dead_locked` posts an error CQE per in-flight async op → `loom_post_cqe` → wake); **Loom-4c** realizes the SQPOLL-kthread teardown: `loom_free` JOINS the kthread FIRST (set `sqpoll_stopping` + wake `sqpoll_park` + spin `sqpoll_exited` + `thread_free`) before the quiesce, then makes the spec's `Teardown`-wakes-the-wait-list action LITERAL via `poll_waiter_list_wake(&l->cq_waiters)` | quiesce every in-flight async op before freeing the ring Burrow: under the client's `c->lock`, drop the tag's registration (no future `on_complete`) + Tflush (a late reply is discarded ownerless); then clunk the pin + free the container; free the loom last (`NoStaleCompletion`). At **Loom-4b/4c** `NoStrandedWaiter` holds **vacuously**: a `loom_enter` caller holds a loom ref for its whole duration, so `loom_free` cannot run while a CQ-waiter sleeps; and `KObj_Loom` is per-Proc + non-transferable, so all concurrent ENTERs are sibling threads that group-terminate together (`SLEEP_INTR`). The SQPOLL kthread holds no loom ref and is joined by the explicit `sqpoll_exited` handshake, not the wait-list. |
| `CqWaitRegister` / `BuggyCqWaitCheck` / `BuggyCqWaitRegisterLate` | **Loom-4b**: `kernel/loom.c::loom_wait_for_completions` (driven by `loom_enter`) — install a `poll_waiter` on `l->cq_waiters` AND re-sample `loom_cq_ready` in one `l->lock`-held step (register-then-observe), then `sleep(&r, loom_cqw_cond, &pw)` (death-interruptible, #811) | the `ENTER` waiter (`min_complete >= 1`) that finds a sibling holding the reader role blocks for completions; the cross-lock flag is the wait-list hook (`pw->ready`). `BuggyCqWait*` model the check-before-register order (the bug `CqFlagTracksCq` forbids). |
| `CqWaitCommitOrSleep` | **Loom-4b**: the `loom_cqw_cond` flag read in `sleep()` -- `loom_fanin_cond` over the CQ hook and every client hook when anything is in flight (the fan-in, 2026-10-06; the client half is `loom_role.tla`), entered only while `l->drive_gen` has not moved since the loop top -- + the `loom_cq_ready >= min_complete` / `async_inflight == 0` give-up arms in `loom_wait_for_completions` | the evaluate point: flag set -> return; nothing more can complete -> return; else sleep on the CQ wait-list. The wake co-fires with `PostCqe` (`loom_post_cqe` walks the wait-list after publishing) (`NoMissedCqWake`). |
| `BuggyDoublePost` / the seven `BUGGY_*` flags | (none — these are the disciplines the impl upholds) | snapshot-not-reread; pin-not-re-resolve-at-completion; one-CQE-per-op; never-post-into-a-full-CQ; quiesce-on-teardown; **register-the-wait-hook-before-sampling-the-CQ**; **wake-the-wait-list-on-every-post-and-on-teardown** (`CqFlagTracksCq` / `NoMissedCqWake` / `NoStrandedWaiter`). |

cfgs run with `-deadlock`; `loom.tla`'s `Done` self-loop keeps the
torn-and-drained terminal state from tripping the deadlock check. See
docs/LOOM.md + ARCH §28 (I-29, I-30 reserved at impl).

### Loom-6a/6b source map (registered buffers + READ/WRITE + read-shaped + mutation ops; `loom.tla` unchanged)

**Loom-6a adds no new spec mechanism** — the registered-buffer pin + the
slice-validation are the abstract `reg` slot + the `sqe_arg` / `ValidArgs` model
`loom.tla` reserved from Loom-1 (the `sqe_arg` comment explicitly names "a
malformed / out-of-bounds **buffer** descriptor"). The concrete two-level buffer
resolution maps onto the existing actions + invariants (the Loom-3 precedent):

| Spec action / invariant | Loom-6a source location | Notes |
|---|---|---|
| `UserRegister(obj)` → `reg` slot | `kernel/loom.c::loom_register_buffers` / `loom_resolve_buf` | the registered-buffer TABLE is a second concrete realization of the abstract `reg` slot: `vma_lookup` → one writable anon Burrow → `burrow_ref` the pin + snapshot the contiguous-direct-map kva + len; all-or-nothing install (resolve under `p->as->lock`, swap under `l->lock`, unref displaced outside both). |
| `Consume(o)`: `sqe_arg ∈ ValidArgs` + pin `reg` | `kernel/loom.c::loom_submit_payload` (was `loom_submit_rw`; generalized at 6b-1) | the submit gate: resolve + pin the file handle (`spoor_ref`) AND the registered buffer (an independent `burrow_ref`) together under `l->lock`; bounds-check the `[buf_off, buf_off+len)` slice against the KERNEL snapshot (`ActedArgValidated` — an OOB slice is `arg_bad` → rejected); rights-gate (the *builder* + the *required right* are opcode-selected: WRITE→`RIGHT_WRITE`, every read-shaped op→`RIGHT_READ`). |
| `Dispatch(o)`: act on `snap_arg` + `snap_obj` (`ArgPinnedToSnapshot` + `ObjPinnedToSnapshot`) | `kernel/loom.c::loom_build_read`/`write`/`readdir`/`readlink`/`getattr`/`statfs` | the builder reads only the op's submit-time snapshot (`op->op_fid`/`op_offset`/`op_count`/`buf_kva`) under `c->lock`; WRITE reads the pinned buffer slice; never re-reads the shared SQE fields, never re-resolves `buf_idx`. |
| `PostCqe(o)`: no re-resolve (`ObjPinnedToSnapshot`) | `kernel/loom.c::loom_payload_result` in `loom_async_complete` | the read-shaped ops copy the reply INTO the pinned buffer (`min(reply_len, op_count)`, under `c->lock`): READ/READDIR/READLINK stream bytes; GETATTR/STATFS copy the fixed `struct p9_attr`/`p9_statfs` (the Loom output ABI, `_Static_assert`-pinned). The result is the byte count; the pin is never re-resolved at completion. |
| `Teardown` quiesce (`NoStaleCompletion`) | `loom_reap_terminal` / the #898 `loom_free` abandon / `loom_free`'s `reg_buf[]` sweep | the op's `pinned_buf` `burrow_ref` is released exactly once on reap / quiesce; `loom_free` releases every table pin (the #847 dual-refcount frees the pages once both counts hit 0). |

**Loom-6b-1 (read-shaped ops: READDIR / READLINK / GETATTR / STATFS)** adds no new
spec mechanism either: each is one more `Dispatch` against a pinned `reg` slot
with a `ValidArgs`-checked `sqe_arg` dest slice, mapping onto the SAME rows above
(generalized `Consume`/`Dispatch`/`PostCqe`). The fid-lifecycle ops (WALK / LOPEN
/ LCREATE / CLUNK) are the deferred direct-descriptor seam (task #916) — they
would add a `reg`-slot install/release from the completion path, a genuinely new
mechanism that gets its own model when it lands.

**Loom-6b-2 (metadata-mutation ops: SETATTR / MKDIR / MKNOD / SYMLINK / UNLINKAT /
RENAMEAT / LINK)** adds no new spec mechanism either. Each is one more `Dispatch`
against a pinned `reg` slot: the name(s) / input struct are read FROM the pinned
buffer slice in the build thunk (the `Dispatch`-acts-on-`snap_arg` row, the WRITE
precedent), bounded at submit by the two memory-safety gates (the two-name split
sub-length `<= len`; SETATTR's `len >= sizeof(struct p9_setattr)`) which realize
`ActedArgValidated` (a malformed descriptor is `arg_bad` → rejected at `Consume`).
The **two-fid ops (RENAMEAT / LINK)** pin a SECOND `reg` slot (`op->pinned2`): the
spec models ONE representative `reg`/`snap_obj` per op, but the I-30 properties
(`ObjPinnedToSnapshot` + `ActedUnderAdmittedRights`) are PER-OBJECT, and the
second pin is the identical mechanism (resolve + snapshot at `Consume`, never
re-resolve at `PostCqe`) applied to a second object — the single-`reg` model is a
faithful abstraction of N independent pins, so no module extension is needed (the
same reasoning as a multi-fid op being one `Dispatch`). The mutation reply is
scalar, so `PostCqe` copies nothing (the `loom_scalar_result` default).

The untrusted-server payload-count bound is the documented v1.x seam (shared with
#841 / Loom-4-F4; the `min(reply_len, op_count)` clamp makes a hostile count safe
regardless). The 3-module suite is re-run clean as the Loom-6a/6b pre-commit
gate; the formal focused audit lands at Loom-6c over the whole 6a+6b surface.

---

## loom_sq.tla — SQ-1 (the SQ slot handoff; spec-first, 2026-10-12)

Status: **TLC-green** (run `work/oct12-sq1/tlc-20261012T072500Z`, HEAD 46f07edc2).
A focused module: `loom.tla` gives every op its own slot and copies atomically at
`Consume`, so it cannot reach a position handed back to the producer and refilled
between the head publication and the copy. That window was live in
`loom_drain_sq` through main a7353c36f (published `sq_head`, THEN read the index
and copied the SQE). The model: one well-behaved producer gated on the published
head, two kernel consumers under `l->lock`, the head's private and published
copies as one variable (the code advances both under the lock). Vault note:
`spec-loom-sq`. The `loom.tla` set was re-run unchanged in the same run (SQ-1
changes the consume ORDER, which `loom.tla` abstracts): clean 2429, liveness
1457, all 7 buggy cfgs still violate their targets.

| Config | Flag | Invariant / Property | Result | Distinct |
|---|---|---|---|---|
| `loom_sq.cfg` | all FALSE | `Invariants` (TypeOK, FifoFidelity, HeadNeverPassesTail, ClaimExclusive) | clean | 188 |
| `loom_sq_liveness.cfg` | Live, all FALSE | `AllConsumed` | clean | 188 |
| `loom_sq_buggy_release_before_copy.cfg` | `BUGGY_RELEASE_BEFORE_COPY` | `FifoFidelity` | violation (6 states: an out-of-range entry's position refilled under the stale claim) | 53 |
| `loom_sq_buggy_unlocked_claim.cfg` | `BUGGY_UNLOCKED_CLAIM` | `FifoFidelity` | violation | 104 |
| `loom_sq_buggy_unlocked_claim_exclusive.cfg` | `BUGGY_UNLOCKED_CLAIM` | `ClaimExclusive` | violation | 11 |

A violating run stops at the first counterexample it finds. How many distinct
states it has explored by then depends on how many TLC workers raced to it, but
the verdict does not. Main's re-run of `loom_sq_buggy_unlocked_claim.cfg` in its
own tree (2026-10-12, landing cc422b913) stopped at 110 states with 4 workers
and 51 with 1, against 104 here. Read the Distinct column on a violation row as
"this run", not as a value to reproduce. Clean rows explore the whole space and
do not vary.

| Spec action | Source location | Notes |
|---|---|---|
| `Produce` | `usr/lib/libthyla-rs/src/loom.rs::Ring::try_submit` | acquire `sq_head`, refuse when `tail - head >= entries`, write the SQE and its 1:1 index, release `sq_tail`. The only SQ producer in the tree. |
| `Claim` | `kernel/loom.c::loom_drain_sq` (and `kernel/loom_service_frontend.c::loom_private_submit`) under `l->lock` | CORRECT: read the index and copy the SQE (or count it dropped) while still holding the head. |
| `Finish` | `kernel/loom.c::loom_sq_release` | advance the private head and release-store the published mirror, still under `l->lock`; the ONLY writer of either (the runner's derived guard checks it). Its KERNEL_TESTS hook is the runtime `Produce` at the permission itself: `loom.sq_release_after_copy` / `_after_index` / `_after_copy_chain`. |
| `Terminated` | -- | stutter so TLC's deadlock check stays on everywhere else. |

## loom_multishot.tla — Loom-5 (the multishot op lifecycle; spec-first)

Status: **TLC-green; the Loom-5 SPEC is landed, the Loom-5 IMPL is pending
(#909).** A NEW focused module (not an extension of `loom.tla`): the audited
core models the CQ as `cq \subseteq Ops` (at most one unreaped CQE per op),
which is gate-tied for its 8 cfgs and structurally cannot represent multishot's
MULTISET CQ (several unreaped CQEs from one op). Refactoring the frozen,
already-audited core to a count-CQ would invalidate its landed counterexamples;
instead multishot gets its own module with a COUNT CQ (`cq[o] \in Nat`), the
scheduler-suite precedent (`sched_oncpu.tla` + `sched_alpha.tla`).

Models a multishot op as one SQE -> MANY CQEs: arm once, a `LOOM_CQE_MORE`-set
CQE per event (the op re-arms), then EXACTLY ONE terminal (MORE-clear) CQE, and
NOTHING after. Pins **I-29 generalized to a stream** (`ExactlyOneTerminal` +
`TerminalEndsStream`), the **I-30 pin held ACROSS shots** (`ObjPinnedAcrossShots`
— the clunk+reuse-between-shots amplification), per-shot **CQ back-pressure**
(`CqNeverOverfull`), and **teardown-quiesce** (`NoStaleAfterTeardown`). A
single-shot op is the 1-shot special case (its lone CQE is its terminal).

Safety: TLC-clean at `Ops = {o1, o2}, CQ_CAP = 2, MAX_INFLIGHT = 2,
MAX_SHOTS = 2` — 2940 distinct states.
Liveness: TLC-clean (`EventuallyTerminal`, `ALLOW_TEARDOWN = FALSE`) — 1633 states.

| Config | Flag | Invariant / Property | Result |
|---|---|---|---|
| `loom_multishot.cfg`                          | all FALSE, teardown on       | `Invariants` (13)        | clean (2940) |
| `loom_multishot_liveness.cfg`                 | Spec_Live, no teardown       | `EventuallyTerminal`     | clean (1633) |
| `loom_multishot_buggy_double_terminal.cfg`    | `BUGGY_DOUBLE_TERMINAL`      | `ExactlyOneTerminal`     | violation |
| `loom_multishot_buggy_shot_lost_on_full.cfg`  | `BUGGY_SHOT_LOST_ON_FULL`    | `CqNeverOverfull`        | violation |
| `loom_multishot_buggy_resolve_at_shot.cfg`    | `BUGGY_RESOLVE_AT_SHOT`      | `ObjPinnedAcrossShots`   | violation |
| `loom_multishot_buggy_more_after_terminal.cfg`| `BUGGY_MORE_AFTER_TERMINAL`  | `TerminalEndsStream`     | violation |
| `loom_multishot_buggy_stale_after_teardown.cfg`| `BUGGY_STALE_AFTER_TEARDOWN`| `NoStaleAfterTeardown`   | violation |

| Spec action | Source location (Loom-5 impl, #909) | Notes |
|---|---|---|
| `UserProduce(o, ms)` / `Consume` | `kernel/loom.c::loom_submit_one` (the `LOOM_SQE_MULTISHOT` flag in `loom_sqe.flags`) | a multishot SQE is admitted once: the I-30 pin (`spoor_ref`) + tag are taken at submit and held for the WHOLE stream (released at the terminal). So is its op, one of the `cq_entries` the ring was made with: with none free the SQE is not consumed. The model has no such limit; the code admits less than it, never more, and a stream's progress needs no free op. |
| `ReplyArrives` / `PostShot` | `kernel/loom.c::loom_async_complete` (the multishot branch: post a `LOOM_CQE_MORE`-set CQE, RE-ARM the op instead of reaping it) | each non-terminal reply posts a MORE CQE under `l->lock` (no sleep) and re-issues the request; the pin is reused, never re-resolved (`ObjPinnedAcrossShots`). |
| `PostTerminal` | `kernel/loom.c::loom_async_complete` (the terminal branch: clear MORE, move to terminal, reap the container) | the terminal reply (EOF / error / cancel) posts the MORE-clear CQE + ends the stream (`ExactlyOneTerminal`, `TerminalEndsStream`); back-pressure holds it on a full CQ. |
| `Teardown` | `kernel/loom.c::loom_free` quiesce + `p9_client_abandon_async` | an armed multishot op is quiesced (no late shot) — the #898 / #845 path, now covering a re-armable op (`NoStaleAfterTeardown`). |
| the five `BUGGY_*` flags | (none — disciplines the impl upholds) | exactly-one-terminal; never-post-a-shot-into-a-full-CQ; pin-not-re-resolved-per-shot; no-MORE-after-terminal (the Tapestry recycle-gate); quiesce-the-armed-op-on-teardown. |

---

## loom_order.tla — Loom-5 (LINK / DRAIN inter-op ordering; spec-first)

Status: **TLC-green; the Loom-5 SPEC is landed, the Loom-5 IMPL is pending
(#909).** A NEW focused module: LINK/DRAIN is an ADMISSION-ORDERING concern over
an ORDERED chain of ops (submission order = SQ-index order), modeled with integer
indices + a `Pred(i)` predecessor set (empty for `i = 1`, so no index leaves
DOMAIN) — orthogonal to the multishot stream lifecycle and the core CQ shape.

LINK (chain): a linked op starts only after its predecessor completes
SUCCESSFULLY; a link member's FAILURE cancels the rest of the chain, each
cancelled op posting EXACTLY ONE -ECANCELED CQE. DRAIN (barrier): a drain op
waits for ALL prior; post-drain ops wait for the drain. Pins `LinkOrdered`,
`DrainOrdered`, `EveryDoneOpPosted` (I-29 no-lost: a cancelled op is never
silently dropped), `NoOrphanCancel`, and the liveness `EverySubmittedPosts` (a
failed link must cancel its successors so they don't strand).

Safety: TLC-clean at `N = 3` (link/drain flags + completion result chosen
nondeterministically -> all 2^N x 2^N topologies) — 1505 distinct states.
Liveness: TLC-clean (`EverySubmittedPosts`) — 1505 states.

| Config | Flag | Invariant / Property | Result |
|---|---|---|---|
| `loom_order.cfg`                          | all FALSE                  | `Invariants` (7)        | clean (1505) |
| `loom_order_liveness.cfg`                 | Spec_Live                  | `EverySubmittedPosts`   | clean (1505) |
| `loom_order_buggy_link_reorder.cfg`       | `BUGGY_LINK_REORDER`       | `LinkOrdered`           | violation |
| `loom_order_buggy_drain_jumps_ahead.cfg`  | `BUGGY_DRAIN_JUMPS_AHEAD`  | `DrainOrdered`          | violation |
| `loom_order_buggy_cancel_no_cqe.cfg`      | `BUGGY_CANCEL_NO_CQE`      | `EveryDoneOpPosted`     | violation |
| `loom_order_buggy_cancel_skips.cfg`       | `BUGGY_CANCEL_SKIPS`       | `EverySubmittedPosts` (temporal) | violation |

| Spec action | Source location (Loom-5 impl, #909) | Notes |
|---|---|---|
| `Submit` / `Start` | `kernel/loom.c::loom_submit_one` (the `LOOM_SQE_LINK` / `LOOM_SQE_DRAIN` flags) + the admission gate | a linked successor is held until its predecessor's terminal CQE; a drain barrier until all prior terminal (`LinkOrdered` / `DrainOrdered`). |
| `Complete` / `CancelVictim` | `kernel/loom.c::loom_async_complete` (on a link member's terminal CQE: dispatch the next link, or cancel the chain) | a non-ok link member cancels its successors, each posting one -ECANCELED CQE (`EveryDoneOpPosted` / `NoOrphanCancel`); no successor strands (`EverySubmittedPosts`). The code cancels in two steps: `LOOM_CHAIN_CANCELLING` from the claim until the CQE is posted, and HELD again when the ring had no room after all. No entry goes back to the ring while one is in that state, so the failed predecessor is still there for the next try. |
| the four `BUGGY_*` flags | (none — disciplines the impl upholds) | link-ordering; drain-ordering; a-cancelled-op-still-posts-a-CQE; the-cancel-actually-fires (no strand). |

cfgs run with `-deadlock`; each module's `Done` self-loop keeps the
all-terminal state from tripping the deadlock check. The three modules together
are the Loom-5 pre-commit gate; see docs/LOOM.md §7 + §10.

## death_wake.tla — the #811/LS-5 group-terminate death-wake cascade (HOLOTYPE RW-2 SA-1)

Spec-first re-enabled for this surface (user-directed 2026-06-10; CLAUDE.md). The
model pins the EXISTING, audit-clean impl — the design-level proof of the
no-lost-death-wake (I-9 generalized) + exactly-once-ZOMBIE (I-24) the #809/#811
audits established by prose. The clean cfg is TLC-green; `death_wake_buggy.cfg`
(`BUGGY_OBSERVE_BEFORE_REGISTER`) is the executable counterexample of the
#809-audit F1 lost-wake / non-reaping hang.

| Spec action | Code site | Invariant pinned |
|---|---|---|
| `SleepBegin` / `AcquireLock` / `RegisterObserve` (the CORRECT register-then-observe under `wlock`) | `kernel/sched.c::sleep` + `tsleep` — take per-Thread `wait_lock`, register (`rendez_blocked_on` + `THREAD_SLEEPING`), re-check `group_exit_msg` (+ the LS-5 latch via `thread_die_pending`) BEFORE dropping the lock + sleeping | `NoLostDeathWake` / `NoStuckSleeper` (I-9): a registered-then-observed sleeper either sees `gflag` and dies or is found+woken by the walk. |
| `RegisterBuggy` / `SleepBegin` buggy leg (observe BEFORE register, OUTSIDE the lock) | (none — the anti-pattern the impl does NOT do; the buggy cfg only) | the lost-wake window: `BUGGY_OBSERVE_BEFORE_REGISTER` makes `NoLostDeathWake` fail. |
| `CascadeSet` (publish `gflag` once) | `kernel/proc.c::proc_group_terminate` — the set-once `group_exit_msg` RELEASE CAS | set-once; the RELEASE precedes the per-Thread walk. |
| `CascadeWalk(t)` (per-Thread wake under `~wlock[t]`) | `proc_death_wake_locked` (since thread-model C5 the one walk `proc_group_terminate` and exec's claim, `proc_exec_claim`, share; every `rendez_blocked_on` including `debug_rendez`) and `proc_interrupt_terminate_wake` (the same walk minus `debug_rendez`) — walk `p->threads` under the Proc's `threads_lock` (thread-model C3; it was `g_proc_table_lock`), take each peer's `wait_lock`, read `rendez_blocked_on`, `wakeup()` (Option-A stack-pin: lock held across the wake) | the cascade wakes only a SLEEPING peer it can lock (never one mid reg-obs). |
| `Resume(t)` / `RunCheckpoint(t)` (die at the EL0-return tail) | `arch/arm64/exception.c::el0_return_die_check` (sync + IRQ-from-EL0 tails) — a flagged Thread `sched()`s away noreturn; a woken sleeper returns `*_INTR` then dies at the tail | `ZombieImpliesAllDead` (I-24): no Thread runs at EL0 after the ZOMBIE transition. |
| `ProcReap` (last out → ZOMBIE, set once) | `proc.c::thread_exit_self` / `exits` last-Thread-out `proc_become_zombie_locked` | exactly-once ZOMBIE; `EventuallyReaps` (liveness) is the witness the hang cannot occur. |

Pre-commit gate: `death_wake.cfg` clean GREEN + `death_wake_buggy.cfg`
counterexample confirmed, on any change to `sleep`/`tsleep`'s register-then-observe,
the `wait_lock`/`rendez_blocked_on` protocol, or `proc_group_terminate`'s cascade.

---

## thread_reap.tla — the thread lifecycle (thread-model C3 first; C1, C5 and C6 extend it)

Spec-first RE-ENABLED for the thread lifecycle (operator vote 2026-10-21,
thread-model decision 1: the Thread reclamation invariant + spec-first, the vote
naming C3's per-Proc thread lock as covered). Model-first: the spec lands before
the code (C3a), and C3b's code is written to it. This first part models one Proc's
thread admission, the EXITING commit, the last thread out (decide, drop every lock,
close), the group claim and `wait_pid` (ARCH §7.3.1). Every action is ONE critical
section; each buggy cfg splits one of them in two with the lock free between.
C1 (C1a spec-first, then C1b) adds the final switch-out, the reaper and the free,
exec's wait for its dead peers and `wait_pid` freeing only the Proc (ARCH §7.3.2,
section 28 I-48, Thread reclamation). C5 (spec-first again) replaces exec's single
action with the claim that dooms every other thread, the abandon on group death and
the swap (ARCH §7.3.3, LINEAGE L-2b); exits split into a voluntary one, which has no
fairness, and a death-driven one, which has it, so an exec is shown to end only
because its claim kills its peers.
C6 (spec-first) adds identity: `pidtid`, the threads whose tid is the pid
(ARCH §7.3.4). The Proc's first thread holds it; the execer takes it at the swap.

| Spec action | Code site | Invariant pinned |
|---|---|---|
| `Admit(s, t)` (one `threads_lock` hold: claim + cap checked against the live count (`CapCount`), then linked, `live++`; `s` a RUNNING thread of the Proc) | `kernel/proc.c::proc_thread_admit` from both user spawn arms (`kernel/syscall.c::sys_thread_spawn_handler` + `viv_clone_thread`), after an unlinked `thread_alloc_*` | `NoAdmitAfterClaim` (C0's refusal, now exact), `CapExact` (the thread budget exact, no longer a TOCTOU floor), `ExitedNotCharged` (no create is refused while the live count has room, so a join followed by a create succeeds though the joined thread awaits its reaper; operator vote 7, 2026-10-22), `ListBound` (the list exceeds the cap only by threads on a CPU or in a reaper's hand), `LiveMatches` |
| `CapCount` with `BUGGY_CAP_COUNTS_EXITED` | (none after vote 7 -- the C3/C1b shape: `proc_thread_room_locked` charged `thread_count`, so a joined thread counted until its resume path freed it) | `thread_reap_buggy_cap_counts_exited` violates `ExitedNotCharged` |
| `AdmitCheck` / `AdmitLink` (`BUGGY_ADMIT_SPLIT`) | (none -- the pre-C3 shape: the lockless claim pre-check, then `proc_thread_cap_ok`, then `thread_create_user`'s link, three holds; both checks survive as lockless pre-checks, decided again inside the admit) | `thread_reap_buggy_admit_claim` violates `NoAdmitAfterClaim`; `thread_reap_buggy_admit_cap` violates `CapExact` |
| `AdmitFree(t)` (`BUGGY_SPAWNER_FREE`) | (none -- a creation path that is not a RUNNING thread of the Proc; the code asserts the spawner is) | `thread_reap_buggy_spawner` violates `CloseStable` |
| `Claim` (under `g_proc_table_lock` AND `threads_lock`) | `kernel/proc.c::group_terminate` -- the set-once `group_exit_msg` CAS + code/sig/close flags inside the Proc's thread lock, callers holding `g_proc_table_lock` | a reader under either lock reads the claim exactly |
| `ExitDecide(t)` (one `threads_lock` hold: another live -> commit EXITING + `live--`; else the last out -> "closing") | `kernel/proc.c::thread_exit_self` / `exits_term`, via `thread_commit_exiting_locked` (the only writer of `THREAD_EXITING`) | `OneLastOut`, `NoOrphanedProc`, `LiveMatches` |
| `ExitRead` / `ExitApply` (`BUGGY_COUNT_SPLIT`) | (none -- the read of the live count and the commit in separate holds) | `thread_reap_buggy_count` violates `NoOrphanedProc` (both see another live, neither is last, nobody publishes ZOMBIE) |
| `Leave(t)` (the last out leaves the address space once it is the only thread on the list; ARCH 7.9) | `kernel/proc.c::proc_leave_space_at_exit`, between `proc_exit_last_out` and the territory: `proc_wait_alone`, then `proc_leave_space_locked` under `g_proc_table_lock` | `NoSwapWhileOnCpu`; `thread_reap_buggy_leave_early` (no wait) violates it |
| `CloseDone(t)` (one `g_proc_table_lock` hold: the commit under the nested `threads_lock`, then ZOMBIE) | the last-out tail of `thread_exit_self` / `exits_term`: `proc_release_territory_at_exit`, the commit, `proc_become_zombie_locked` | `CloseStable` (the drop-and-retake's premise), `ZombieImpliesAllExiting` |
| `CloseZombie` / `CloseCommit` (`BUGGY_ZOMBIE_BEFORE_COMMIT`) | (none -- ZOMBIE published in a hold before the commit) | `thread_reap_buggy_zombie` violates `ZombieImpliesAllExiting` (`wait_pid_for` extincts on a ZOMBIE with a live thread) |
| `SwitchOut(t)` (the final `sched()` of an EXITING thread; the resume path that clears `on_cpu` keeps it in a local) | `kernel/sched.c`: both resume tails (`sched()` after `cpu_switch_context`, `sched_finish_task_switch` for a new thread's trampoline) read the decision (EXITING, not `g_kproc`) BEFORE the RELEASE clear of `prev->on_cpu`, while `on_cpu` still pins the thread | `NoParkedDead`, `ExitedThreadsFreed` |
| `ReapUnlink(t)` / `ReapUnlock(t)` (the reaper: one `threads_lock` hold to fold, clear the focus and unlink; the unlock is its last touch of the Proc) | `kernel/thread.c::thread_reap_dead`, called by both resume tails after the run-queue lock is released and before interrupts are restored; it frees the stack and the slot after the unlock | `ExactlyOnce` (no claim: no other path frees a user thread), `NoFreeOnCpu`, `ProcFreedLast` |
| `FreeEarly(t)` (`BUGGY_FREE_ON_CPU`) | (none -- a free on THREAD_EXITING alone, without the final switch-out: the #788 shape) | `thread_reap_buggy_free_on_cpu` violates `NoFreeOnCpu` |
| `Sweep(t)` (`BUGGY_TWO_REAPERS`, `BUGGY_REAP_AT_SPAWN`) | (none after C1 -- the shapes C1 deletes: `proc_reap_exited_threads` at each spawn and at exec, and `wait_pid_for`'s per-thread `thread_free` walk) | `thread_reap_buggy_two_reapers` violates `ExactlyOnce`; `thread_reap_buggy_reap_at_spawn` violates `ExitedThreadsFreed` (the 10-19 freeze's leftover, `seam-exited-threads-wait-for-a-create`) |
| `ExecClaim(s)` (one `threads_lock` hold, after the new image loaded: refused under the group claim or another exec's, else `exec_task = s`) | `kernel/proc.c::proc_exec_claim` from `kernel/syscall.c::sys_execve_core`, between `exec_load_into`'s success and `proc_exec_replace`; then the death wake (`proc_death_wake_locked`, factored out of `group_terminate`) | `OneExecer`, `DoomedNeverLast` |
| `Doomed(t)` / `DeathReaches(t)` (an exec by another thread is death) | `kernel/include/thylacine/proc.h::proc_exec_dooms`, read by `kernel/notes.c::thread_die_pending` + `thread_group_death_pending`, `kernel/proc.c::el0_return_die_check` + `el0_stop_park`'s death checks; refused by `proc_thread_admit` and the spawn pre-checks; `caught_candidate` skips a doomed thread | `ExecResolves`; `thread_reap_buggy_doom_missed` (the predicate lacks the exec leg) violates it |
| `DieDecide(t)` / `ExitDecide(t)` (the exit body, driven by a death or not) | `thread_exit_self` from the die-checks, or from the thread's own exit; `exits_term` sends a thread an exec dooms there as it sends one in a dying group, and `sys_exit_group_handler` makes no group claim for it, so a doomed thread's own `exits()` or exit_group is an exit body, never a `Claim` (ARCH 7.3.3, operator vote 2026-10-26) | (fairness: only a death obliges an exit) |
| `ExecCheck` / `ExecDoom` (`BUGGY_EXEC_PERTHREAD`) | (none -- LINEAGE L-2b's first sketch: per-thread die flags, the own-flag check and the peers' flags in two holds) | `thread_reap_buggy_exec_perthread` violates `DoomedNeverLast` (two execs doom each other; the last closes the Proc with no group death) |
| `ExecAbort(s)` (group death reaches the execer: claim cleared, exec abandoned) | `kernel/proc.c::proc_exec_claim`'s wait: `sleep_death_only` until `live_threads == 1`, woken by `proc_exec_live_dropped_locked` at each `live_threads` decrement; returns failure on `thread_group_death_pending(self)` and `sys_execve_core` drops the new image | `ExecResolves` |
| `ExecSwap(s)` (the swap, once `s` is the only thread on the list; clears the claim; `s` takes the pid as its tid, C6) | `kernel/proc.c::proc_exec_replace`: waits for `thread_count == 1` under the thread lock (`proc_wait_alone`), then re-checks it at the swap under `g_proc_table_lock` with the thread lock nested, and there clears `exec_task` and sets `self->tid = p->pid` | `NoSwapWhileOnCpu` (F-1, and no peer of the old image survives); `thread_reap_buggy_exec_early` (the swap once the caller is the only LIVE thread) violates it. `PidNamesOne` (the old main has left the list before the execer takes its tid -- its free may follow -- so a tid lookup of the pid, which walks the list under the thread lock, finds one thread) |
| `Init`'s `pidtid = {Main}` (C6: a Proc's first thread takes the pid) | `kernel/thread.c::thread_id_for` (the first create to set `PROC_FLAG_MAIN_TID` takes `proc->pid`; every later create draws from `kernel/proc.c::proc_id_alloc`, the one id space) | `PidNamesOne` |
| `ExecClaim(s)` with `BUGGY_PID_AT_CLAIM` | (none -- the execer taking the pid in the claim's hold, while the old main may still be linked and live) | `thread_reap_buggy_pid_at_claim` violates `PidNamesOne` |
| `WaitPid` (C1: frees only the Proc, once the count read under the zombie's thread lock is zero) | `kernel/proc.c::wait_pid_for`: after `proc_unlink_child`, waits for `thread_count == 0` read under the zombie's `threads_lock`, then `proc_free` | `ProcFreedLast`, `EventuallyReaped`; `thread_reap_buggy_waitpid_unlocked` (a bare load of the count) violates `ProcFreedLast` |

2026-12-14 (vote M87): `thread_release`, under `AdmitFree`'s `thread_free_unlinked` and every
joiner's and creator's free, refuses a thread a run tree has taken that has not exited
(`Thread.queue_mark`) instead of walking the run trees for it. The model's frees are the
resume path's and the creator's of a thread never admitted, neither of which a run tree has
held, so no action changes; its cfgs re-ran with the batch's TLC (thyla-pi (Raspberry Pi 5), TLC 2.19, the checker's flags `-workers 1 -deadlock -lncheck final`, 2026-12-14): thread_reap.cfg clean, 9494 distinct states, the checker's pin, and each of its 14 buggy cfgs reports the property the checker names.

2026-12-26 (S29-526, ARCH 7.9): `Leave` is a step of its own between "closing" and the close. The
clean count is 5678, where it was 9494: the last out waits for its peers' last switch-outs before
the Proc is a ZOMBIE, so no state has a ZOMBIE beside a peer that is still in its exit tail. The
same model without the wait has 11314. The wait has no exception to model: `proc_alloc` makes no
Proc without an address space. TLC's build of 2026-12-24 on the Mac, 2026-12-26: clean, and each
of the 15 buggy cfgs reports the property the checker names. The checker refuses a cfg that it
does not name; the one for `Leave` stood beside it unnamed and was run by nobody (S29-579).

What the model does not see, so the green reads no larger: two Procs (the
one-thread-lock-per-CPU rule, which the kernel asserts under KERNEL_TESTS), the
death-wake walk itself (`death_wake.tla`), CPUs (the reaper running before its CPU
runs anything else is the resume path's code, not an action), kernel threads (freed
by their joiners), and the clear-child-tid store, which follows the commit and must not sleep
(`demand_page_locked` refuses the file page-in to a thread that is not RUNNING;
a kernel test pins it). Nor does it see who makes the group claim: `Claim` is
enabled whenever none is made, so the lone exit a doomed thread takes at its own
`exits()` lies inside behaviours the model already explores. So does the other
order: `exits_term`'s live-peer path and exit_group read the exec claim, then
make the group claim after an unlock, so an exec claim taken between the two is
met by a `Claim` during its wait, which `ExecAbort` answers. And `WF(DieDecide)`
assumes a death that reaches a thread is taken: a thread whose death is held
(`thread_death_held`, here `loom_free`'s join of its SQPOLL kthread) defers it
until the join returns. That bound lies outside the model, so `ExecResolves`
holds only as far as the join ends. (The other hold, an exit close, is the last
live thread's, which a doomed thread never is.)

Pre-commit gate: `specs/check-thread-reap.sh` -- the clean cfg green at its pinned
state count and every buggy cfg violating the named invariant -- on any change to
thread admission, the EXITING commit, the last-out close, the group claim,
the final switch-out and its reaper, exec's claim, wake and wait, any death
predicate's exec leg, or `wait_pid_for`'s zombie wait.

---

## pipe.tla — P5-pipe (section added at RW-10; the spec landed P5)

Models the two-direction pipe wait/wake state machine (I-9 specialized):
bounded ring + reader/writer sleep/wake pairs + EOF/EPIPE on close and on
the hangup. Two clean cfgs (`pipe.cfg`, two threads; `pipe_multi.cfg`, three,
so two sleep on one side) + 7 buggy cfgs: four that each drop one wake edge
(`read_no_wake_writer` / `write_no_wake_reader` / `close_read_no_wake_writer`
/ `close_write_no_wake_reader`), `wake_one_reader` (a write wakes one chosen
reader, the single-waiter wakeup the multi-waiter lift retired), and the
hangup's two (`hangup_no_wake_writer`, `hangup_takes_bytes`).

| Spec action | Code site | Invariant pinned |
|---|---|---|
| `ReadDrain` / `ReadEof` / `ReadSleep` | `kernel/pipe.c::pipe_read` (drain under the pipe lock; EOF when write end closed or hung up + ring empty; sleep on the ring's poll list otherwise, `poll_block_locked`) | a reader sleeps only when the ring is empty AND the write end is open |
| `WriteAppend` / `WriteEpipe` / `WriteSleep` | `kernel/pipe.c::pipe_write` (append under the lock; `-T_E_PIPE` when the read end is closed or the write end hung up, with the synthetic `pipe` note except on the CNBFRAME arm; sleep when full) | a writer sleeps only when the ring is full AND the read end is open |
| `CloseRead` / `CloseWrite` | `kernel/pipe.c` close paths (wake the OPPOSITE side's sleepers on every close) | the buggy cfgs prove dropping any close-wake edge strands a sleeper |
| `HangupWrite` (P3b; `writeOpen` tracks the held end) | `kernel/pipe.c::pipe_hangup_write` (write_eof under the lock, then the one wake; no ref drop) + both write arms refusing on `write_eof` | `NoStuckWriter` (`hangup_no_wake_writer`: a hangup that wakes readers only strands a writer) + the action property `NoByteAfterEof` (`hangup_takes_bytes`) |

Pre-commit gate: `pipe.cfg` + `pipe_multi.cfg` clean + every
`pipe_buggy_*.cfg` (7) violated, on any change to `kernel/pipe.c`'s
wait/wake, close or hangup paths.

---

## asid.tla — RW-1 B-F1 (the rolling-ASID allocator; spec-first re-enabled, model-first)

Models the Linux-arm64-style generation-rollover allocator (I-31). Written +
TLC-green BEFORE the impl (`d742ffa`); the focused audit (`d40dbbb`) fixed
the spec's own F1 (ownerless reservation reclaim the impl never had — the
`rproc` ownership model; cfg bounds >= 4 Procs). Clean cfg + 5 buggy cfgs
(`rollover_steals_active` / `fast_no_regen` / `fast_no_flush_check` /
`no_flush_pending` / `reserve_value_only`).

| Spec action | Code site | Invariant pinned |
|---|---|---|
| `FastSwitch(c, p)` | `arch/arm64/asid.c::asid_check_and_switch` generation-match fast path — lockless `xchg` publish into `active_asids[cpu]` | `NoActiveAlias`: the publish makes the ASID visible to a concurrent rollover BEFORE the switch writes or keeps TTBR0 |
| `SlowSwitch(c, p)` | `asid.c::new_context` under `g_asid_lock` — claim a free ASID or roll the generation (reset bitmap; preserve each CPU's active ASID into `reserved_asids[cpu]`; set per-CPU `flush_pending`) | `ActiveClaimed` + rollover preserves active/reserved (a running CPU is never yanked) |
| `Deschedule(c)` | the context switch away from a Proc (the per-CPU active slot becomes reclaimable only via the rollover's reserve pass) | — |
| `CacheTranslation(c)` | (hardware TLB fill; no code site) — cleared by the `flush_pending` local `tlbi` consumed at the next switch | `NoStaleTLB`: no CPU runs on a translation cached under a previous generation's aliasing |

Pre-commit gate: `asid.cfg` clean + the 5 buggy cfgs on any change to
`arch/arm64/asid.c` or the context-switch pre-hook.

---

## sched_oncpu.tla — deep-smp-review (the #860 DIAGNOSTIC; counterexample-only)

Models the PRE-redesign scheduler: the on_cpu protocol + the off-tree
`g_bootcpu_idle` deadlock-path dispatch. **Maps to NO live code** — the
modeled mechanism was retired at #863; the spec exists to REPRODUCE the #860
class (`prefix860` cfgs) and to prove the in-tree guard (`intree_guard` cfg)
closes it. Per-option cfgs only (no default `sched_oncpu.cfg`), so `make
specs` skips it by design.

| Spec action | Code site | Role |
|---|---|---|
| `DeadlockDispatch(c, prev)` | (RETIRED — was `kernel/sched.c`'s g_bootcpu_idle fallback; history in comments at `sched.c:396,817,973`) | the #860 root cause, reproduced by `sched_oncpu_prefix860*.cfg` |
| `StartSwitch` / `FinishSwitch` / `StealSrc` / `Resume` | the on_cpu multi-step switch as it existed pre-redesign | the substrate the diagnostic needs |

---

## sched_alpha.tla — deep-smp-review (the SMP-redesign GATING model)

The target-design model the redesign (#863) was validated against: per-CPU
**pinned in-tree idle** (`IsPinned(t) == t \in CPUs` — each CPU's idle thread
lives in its own runq and is never stolen), the multi-step switch with the
on_cpu handoff, stealing, and `Place`. TLC-green (2-CPU + 3-CPU cfgs).

| Spec action | Code site | Invariant pinned |
|---|---|---|
| `StartSwitch(c)` / `FinishSwitch(c)` | `kernel/sched.c::sched` + `arch/arm64/context.S::cpu_switch_context` — the two-step switch with the `prev_to_clear_on_cpu` handoff | I-21-adjacent migration safety: a ctx/kstack is never written by two CPUs concurrently |
| `StartSwitch(c)` with `kind = "yield"` | `kernel/sched.c::sched` with prev RUNNING — driven by tick preemption AND (since #33) voluntarily by `sched_yield_hint` / `SYS_YIELD` | the yield requeue is the already-modeled transition; no new protocol step |
| `StealCand(c)` / `RemoveFromRunq` | `kernel/sched.c::try_steal` (pinned idles excluded — `cpu_pinned`) | steal never moves a pinned idle; no double-enqueue |
| `Place(t)` | `kernel/sched.c::ready` / `ready_on` | a woken thread lands in exactly one runq |

`SYS_YIELD` (#33) adds NO spec change: `sched_yield_hint`'s dispatch path IS
`StartSwitch(kind="yield")`, and its fast path (skip `sched()` when the only
local tree occupant is the pinned idle — the `cpu_has_queued_work` head
peek) is a model *stutter* (no state change), trivially within the envelope.

Pre-commit gate: `sched_alpha.cfg` + `sched_alpha_3cpu.cfg` clean on any
change to the on_cpu protocol, the pinned-idle dispatch, or `try_steal`.

**Model gaps, named (merge audit r2, 2026-11-04).** `IsPinned(t) == t \in CPUs`: the only
pinned threads here are idles, and idles never sleep, so no pinned thread is ever Placed.
The boot thread and pinned kthreads do sleep, so this model's green never covered a pinned
thread's wake (`select_target_cpu` returning its `last_cpu`; test
`scheduler.pinned_wake_goes_home`). And no scheduler model has bands (`scheduler.tla` has
none, `sched_oncpu.tla` says it is band-agnostic), so I-8's liveness cfgs say nothing about
any leg of ARCH 8.3. Both rest on prose and tests.

## allowance.tla — Menagerie build-arc 2 (the hardware allowance; spec-first re-enabled, model-first)

The per-Proc hardware allowance that scopes `CAP_HW_CREATE` (I-34;
MENAGERIE.md §4). Spec-first RE-ENABLED for this surface (user-voted
2026-06-15) because the central hazard is an SMP race (the
capability-revocation-vs-in-flight-create class). Written + TLC-green BEFORE
the impl (spec `1602e37`; the impl follows in the next commit). The model is
the KERNEL mechanism; the warden is the implicit actor driving Confer/Revoke.

| Spec action | Code site | Invariant pinned |
|---|---|---|
| `Confer(d, N, A)` | `kernel/allowance.c::proc_confer_allowance` (the warden's set-once-at-spawn grant) | the conferred set ⊆ node (ConferredWithinNode — the warden's grant policy) |
| `CreateBegin(d, r)` | `kernel/allowance.c::allowance_permits` (the lock-free gate) at `kernel/syscall.c::sys_{mmio,irq,dma}_create_handler` | the gate check: r ∈ allowance |
| `CreateCommit(d)` | `kernel/allowance.c::allowance_handle_alloc` (re-check `revoked` under `allowance->lock` then `handle_alloc`; a revoked allowance aborts with `-T_E_ACCES`, an answer the model does not carry) | HandlesWithinAllowance — the revoke-vs-create race loses nothing |
| `Revoke(d)` | `kernel/allowance.c::proc_revoke_allowance` (set `revoked`) + the caller's `proc_group_terminate` | RevokedFullyCleared — the handle-axis teardown |
| (rfork inherit) | `kernel/allowance.c::allowance_clone_into` (in `rfork_internal`) | AllowanceWithinConferred — a child is never broader than its parent |

Invariants: HandlesWithinAllowance (the gate + the race), AllowanceWithinConferred
(never widened), ConferredWithinNode (the grant ⊆ node), RevokedFullyCleared
(fully revoked on teardown) + the `EventuallyResolves` liveness witness (the
re-check gate cannot wedge an in-flight `SYS_*_CREATE` against a concurrent revoke).

Pre-commit gate: `allowance.cfg` clean GREEN + the 4 buggy cfgs
(`allowance_buggy_revoke_race` [the headline SMP race -> HandlesWithinAllowance]
/ `allowance_buggy_revoke_leak` / `allowance_buggy_confer_widen` /
`allowance_buggy_self_widen`) confirmed failing on any change to the gate
protocol, the confer/revoke path, or the clone-inherit.

## loom_devgone.tla — Menagerie build-arc 4 (the Loom device-gone terminal CQE; spec-first re-enabled, model-first)

The I-29 device-gone extension (MENAGERIE.md §10): a 9P session death completes
every in-flight Loom op with a reason-tagged terminal CQE -- a backing-device-gone
session (a clean peer-gone EOF) yields the device-gone `-P9_E_NODEV` terminal,
distinct from a generic transport `-P9_E_IO`. A FOCUSED module (the
`loom_multishot` / `loom_order` precedent; the audited `loom.tla` core untouched --
`loom.tla`'s `Teardown` is the RING destroy [abandon, no CQE], this is the
orthogonal SESSION death [complete WITH a reason-tagged CQE]). Written + TLC-green
BEFORE the impl (spec `6db71fa`).

| Spec action | Code site | Invariant pinned |
|---|---|---|
| `Admit(o)` | `kernel/loom.c::loom_submit_one` -> `p9_client_submit_async` (an async op goes in-flight) | (the op holds a tag; only on a live session) |
| `ReplyComplete(o)` | `kernel/9p_client.c::demux_frame_locked` -> `loom_async_complete` -> `loom_post_cqe` (the #841 demux + the CQE post, one `c->lock` step) | (the ok terminal) |
| `SessionDies(devgone)` | `kernel/9p_client.c::client_mark_dead_locked(c, true)` (each in-flight async op `on_complete(-P9_E_NODEV)`) -- `ReaderSeesEof`: `reader_recv_frame` returning `0` (peer-gone EOF) at the 3 reader sites; `SenderRefused`: a send refused with `P9_TRANSPORT_HUNGUP` at the 6 send sites; or explicitly via `p9_client_mark_devgone` | DeathReasonFaithful (whoever meets it), DeathResultFaithful (the devgone reason -> `err_devgone`), SessionDeathCompletes (no op left in-flight) |
| `PeerGoes` | `kernel/srvconn.c::srvconn_teardown` (both rings' EOF in one critical section), a pipe's last reader closing | (the client has not noticed yet) |
| `LateSubmit(o)` | `p9_client_submit_async`'s `c->dead` arm: completes at once with `client_death_status_locked` | DeathResultFaithful |
| `SessionDies(transport)` | `client_mark_dead_locked(c, false)` (the existing ~8 protocol/error sites + `reader_recv_frame` returning `-1`) | DeathResultFaithful (a transport death -> `err_transport`, the unchanged `-EIO`) |
| `LateReply(o)` (buggy double) | the impl forecloses it: `demux_frame_locked` drops the tag's registration BEFORE completing, so a late reply on a death-completed op dispatches OWNERLESS (no 2nd CQE) | NoDoubleTerminal |
| `Reap(o)` | userspace advances `cq_head` | (drains the CQ) |

Invariants: DeathResultFaithful (the headline -- a death-completed op carries its
session's reason), SessionDeathCompletes (the §10 no-hang), NoDoubleTerminal (the
reply-vs-death race), DevgoneOnlyFromDevgoneSession, ResultSetIffTerminal,
ViaDeathImpliesDead + the `EventuallyTerminates` liveness witness.

Pre-commit gate: `loom_devgone.cfg` clean GREEN + `loom_devgone_liveness.cfg` +
the 5 buggy cfgs (`loom_devgone_buggy_sender_generic` [-> DeathReasonFaithful: a send
that meets the death first] / `loom_devgone_buggy_late_submit` [-> DeathResultFaithful:
an op after the death] / `loom_devgone_buggy_drops_reason` [-> DeathResultFaithful: the
pre-step-4 behavior masking devgone] / `loom_devgone_buggy_leaks_inflight` [->
SessionDeathCompletes: an op hangs past removal] / `loom_devgone_buggy_double` [->
NoDoubleTerminal]) confirmed failing on any change to the death-reason threading,
the `reader_recv_frame` EOF-vs-error split, or the `loom_async_complete` terminal.

---

## loom_role.tla — a waiter reads for every 9P client it waits on (waiters-stops 2026-09-30; generalised to N clients for the multi-client P2, 2026-10-06, spec-first)

A Loom ENTER waiting for the CQE of any of its ring's async ops, in flight on
several SHARED 9P clients: a client's replies are read only by its role holder,
which can be another Proc's synchronous call that hands the role on only to a
synchronous waiter. The waiter scans every in-flight client and pumps one whose
role is free AND whose transport is ready (`p9_client_reader_pump_ready`); with
nothing to pump it hooks each client -- a held role on the role-waiter list, a
free one with nothing to read on the transport's readiness list -- and the CQ
list, and sleeps on one Rendez (LOOM.md 8.6, the 2026-10-06 amendment; ARCH
21.10). The ENTER stands for all three fan-in waiters (the non-SQPOLL ENTER, the
SQPOLL kthread, the dev9p poll pump). A FOCUSED module: `loom.tla`'s
`ReplyArrives` (weak fairness) presumes a reader, and this module discharges
that premise. It is also the model of the handoff, so it carries the two stop
rules the waiter's wake depends on (the `stop_parked` skip and the stopped
designee's re-handoff). History: the 09-30 module (one client, written AFTER
the impl in the waiters-stops round-1 close) modelled the first-client pick and
an unready pump; both are buggy cfgs now (`BUGGY_FIRST_CLIENT_ONLY`,
`BUGGY_UNREADY_PUMP`), and the old (E) `Blind` carve-out in `EnterReturns` is
gone: `NoBlindRecv` is an invariant.

Ops are `Clients \X 0..NSYNC`: `<<c, 0>>` is the ring's async op on client c,
`<<c, i>>` a foreign sync call. `Deferred` clients may hold their async reply
forever (a parked socket read, a QTPOLL arm): no fairness on that reply, and
`EnterReturns` must hold anyway.

Safety + liveness (TLC 2026.10.04, `-workers 1`; `specs/check-loom-role.sh`
pins every count): one client, `NSYNC = 2`, `MAX_STOPS = 1` -- 32296 distinct
states; `NSYNC = 3` -- 1297291 (`loom_role_wide.cfg`, a two-link designation
chain); two clients, `NSYNC = 1`, `Deferred = {c1}` -- 118774
(`loom_role_multi.cfg`, the OPEN-BUGS 2026-10-05 07:52Z strand's shape, clean).
Also checked at spec time, not pinned: `MAX_STOPS = 0` (3715) and `MAX_STOPS = 2`
(102168) on one client, both clean with `EnterReturns`; two clients at
`NSYNC = 2`, safety only, STOPPED BOUNDED (2026-10-06, `-workers 4`): 79,010,570
distinct states to depth 28 with 12,509,489 still queued and no violation -- a
bounded result, not an exhaustive one. Every buggy cfg's counterexample was read: each violates
through the defect it names (first-client-only: the ENTER hooks only the deferred
c1 while c2's reply sits on a free role; ready-hook-when-held: the holder parks
on a stop over a frame that had already arrived). Positive controls (expected
VIOLATED, run on the multi universe): the ENTER sleeps with one client
readiness-hooked and the other role-hooked; returns through c2 with c1's reply
still deferred; a sync reader posts an async CQE; the hook aborts to a rescan;
a role wake and a readiness wake each reach the sleeping ENTER.

| Config | Flag | Invariant / Property | Result | Distinct |
|---|---|---|---|---|
| `loom_role.cfg` | all FALSE, `Clients = {c1}`, `NSYNC = 2` | `Invariants` (7) | clean | 32296 |
| `loom_role_liveness.cfg` | `Spec_Live` | `Invariants` + `EnterReturns` | clean | 32296 |
| `loom_role_wide.cfg` | `Spec_Live`, `NSYNC = 3` | `Invariants` + `EnterReturns` | clean | 1297291 |
| `loom_role_multi.cfg` | `Spec_Live`, `Clients = {c1, c2}`, `NSYNC = 1`, `Deferred = {c1}` | `Invariants` + `EnterReturns` | clean | 118774 |
| `loom_role_buggy_no_role_hook.cfg` | `BUGGY_NO_ROLE_HOOK` (the pre-09-30 ENTER) | `EnterReturns` alone (proves the liveness check discriminates) | violation | 34870 |
| `loom_role_buggy_first_client_only.cfg` | `BUGGY_FIRST_CLIENT_ONLY` (the pre-10-06 pick), multi universe | `EnterReturns` alone | violation | 33864 |
| `loom_role_buggy_unready_pump.cfg` | `BUGGY_UNREADY_PUMP` (the pre-10-06 `pump_once`) | `NoBlindRecv` | violation | — |
| `loom_role_buggy_late_register.cfg` | `BUGGY_ROLE_LATE_REGISTER` | `NoMissedWake` | violation | — |
| `loom_role_buggy_no_role_wake.cfg` | `BUGGY_NO_ROLE_WAKE` | `NoMissedWake` | violation | — |
| `loom_role_buggy_designates_parked.cfg` | `BUGGY_DESIGNATES_PARKED` | `NoMissedWake` | violation | — |
| `loom_role_buggy_stop_keeps_designation.cfg` | `BUGGY_STOP_KEEPS_DESIGNATION` | `NoMissedWake` | violation | — |
| `loom_role_buggy_no_ready_hook.cfg` | `BUGGY_NO_READY_HOOK` | `NoMissedWake` | violation | — |
| `loom_role_buggy_ready_late_register.cfg` | `BUGGY_READY_LATE_REGISTER` | `NoMissedWake` | violation | — |
| `loom_role_buggy_ready_hook_when_held.cfg` | `BUGGY_READY_HOOK_WHEN_HELD` | `NoMissedWake` | violation | — |

| Spec action | Source location | Notes |
|---|---|---|
| `Start(s)` / `Elect(s)` | `kernel/9p_client.c::client_wait`: entry clears `sending`; the loop top returns on `done`, elects on `!c->reader_active` (`be_reader = false`), else clears a stale `be_reader` (F7) and sleeps on `rpc->rendez` (`rpc_wait_cond`) | sending is folded into `Start`: the handoff skips a sender, and a sender self-elects on arrival |
| `ReadFrame(s, o)` | `client_wait`'s reader loop: `reader_recv_frame` + `demux_frame_locked`; its own reply ends the loop, then `reader_active = false` and `client_handoff_reader_locked(c, rpc)` in the same `c->lock` hold | |
| `StopReader(s)` | the reader's recv unwound at a frame boundary (`stop_unwound`): release, hand off, `client_debug_stop_park` -- one `c->lock` hold | stands for every early departure: a caught note (`noteintr`), a death-interrupted recv (the reader loop's `client_self_dying()` break), the send path's self-pump (`client_pump_or_park_locked`). The self-pump of a back-pressured frame first waits holding the role for a reply's bytes or room for the frame (`client_room_or_reply_locked`, votes M65/M66): that is `reading` -- its reply hook on the readiness list catches every arrival, as the recv's wait does -- and its departure unread on room, a death, a stop or (before the session is OPEN, vote M70) the transport's deadline is this action (release + handoff in one `c->lock` hold; the lapse also latches the still-private client dead) |
| `StopWaiter(s)` / `Resume(s)` | `client_wait`'s stop arm: a designee re-hands off (`be_reader` cleared), then `client_debug_stop_park` sets `rpc->stop_parked` under `c->lock` and clears it when the park returns | the non-reader sleep unwinds on a stop (`stop_unwinds`) to reach the arm. The designee branch also stands for F6 (a dying designee hands the role on at the loop top) and the caught-note bounce after the non-reader sleep: each leaves without parking, which is a park whose resume never comes |
| `Handoff(...)` | `client_handoff_reader_locked`: designate a not-done, not-designated, sync, not-`sending`, not-`stop_parked` op and wake it; else `if (!c->reader_active && c->role_waiters) poll_waiter_list_wake(&c->role_waiters_list)` | the spec takes ANY candidate (the code: the lowest tag) |
| `ServerReply(o)` | the server's reply reaching the client's stream; the backend walks its readiness list after the fill (`srvconn` `cn->poll_list`; the pipe's poll list) | a SET over-approximates the FIFO |
| `EnterTop` | `kernel/loom.c::loom_wait_for_completions`: the `ready >= min_complete` / `inflight + admitting == 0` sample, then the in-flight client set (deduped, pinned under `l->lock`) | min_complete is one: both give-up arms read a posted CQE |
| `EnterScan(c)` / `EnterRead(o)` | `p9_client_reader_pump_ready`: under `c->lock`, dead -> DEAD, `reader_active` -> BUSY, `!recv_ready` -> IDLE; else take the role, read what is waiting (`recv_now`, never sleeping) toward one frame + demux it if whole, release, `client_handoff_reader_locked(c, NULL)` | `BUGGY_UNREADY_PUMP` = the old `pump_once`, which took a free role whatever the stream held A frame found in part stays with the client (`rx_got`) and the pump is IDLE: below the model's grain, whose wire holds whole frames -- the part is a frame not yet waiting, whose rest walks the readiness list like any arrival (2026-10-06, S-3). |
| `EnterScanned` / `EnterHooked` | the end of the scan loop / of the hook loop | |
| `EnterHook(c)` | `p9_client_reader_hook` under `c->lock`: dead -> `-P9_E_IO`; held -> the role list (`role_waiters++`); free -> `recv_ready(pw)` registers on the backend's readiness list with its sample: ready -> unregister, 0 (scan again); else hooked | one hook per client: `BUGGY_READY_HOOK_WHEN_HELD` hooks readiness for a held role |
| `EnterCqReg` | `poll_waiter_list_register(&l->cq_waiters, &pw)` + the `do_sleep` sample under `l->lock` (`loom.tla`'s `CqWaitRegister`), which also requires `l->drive_gen` to equal its loop-top sample | the generation is outside the model: what a driver was refused for (a slot, an op, a held-op entry) can come back between its look and its sleep, also by the program's own reaps, which an ENTER reports (`loom_note_reaps`), and a sibling thread's submit links an op on a client the waiter has not hooked (the S-1 self-audit finding; `loom_enter_sees_a_sibling_submit`); the model has none of these, so every op link, re-arm claim and thing that comes back bumps it too |
| `EnterSleep` | `loom_fanin_sleep`: `sleep()` over the CQ hook and every client hook on one Rendez (`loom_fanin_cond`: any flag set); a PARTIAL set (more clients than `LOOM_FANIN_MAX`) `tsleep`s with the 10 ms rescan instead | poll.c's `poll_cond_any_flagged` shape. The SQPOLL kthread's park (`loom_sqpoll_fanin_park`) adds stop and an `sq_tail` / `cq_head` move to the cond |
| `EnterUnhook` | `poll_waiter_list_unregister(&pw)` + `p9_client_reader_unhook` for each client (then the pins' clunk) | |

Invariants: NoMissedWake (the headline, I-9 over the role and readiness lists:
never asleep while some client has a frame waiting, a free role and no designee;
stated without the hooks, so every buggy ENTER can violate it), NoBlindRecv
(the waiter holds a role only over a waiting frame), NoMissedCqWake,
RoleConsistent, HooksConsistent, SleepingUnflagged, TypeOK. NoMissedWake is
discriminated by seven buggy cfgs, NoBlindRecv by one, `EnterReturns` by two;
the rest hold by construction of the actions and guard the model text.
`EnterReturns` is `<>(eph = "returned")`, claimed when some client's async reply
is answered. The model has no stop-flag state, so a resume-then-re-stop is not
representable; `9p_client.handoff_skips_restopped_owner` and
`.stop_parked_owner_not_owed` cover it in code. Out of scope: session death
(`loom_devgone.tla`; `client_mark_dead_locked` also wakes the role list, and a
dead client's hook returns `-P9_E_IO`), a stop of the waiter's own thread, the
flood budget, a second waiter (independent hooks on the same lists, poll.tla's
argument), a frame whose bytes have only started (the trusted-server bound),
and an EL0 holder of a pipe transport's read end stealing the ready bytes.

Pre-commit gate: `specs/check-loom-role.sh` (every cfg's verdict and pinned
count) on any change to the reader election, the handoff,
`client_debug_stop_park`, the role-waiter list, `recv_ready`, the pumps, or a
fan-in waiter's scan, hooks and sleep (`loom_wait_for_completions`,
`loom_sqpoll_main`, `dev9p_poll_service_once`).

---

## reader_frame.tla — the elected 9P reader's recv unwinds at any byte (#90; rewritten for the seam-90 close, 2026-10-06, model-first)

One frame of N chunks, a server with NO fairness in `Spec` (it may stop for good
mid-frame: any process can serve a mount over pipes), two readers: A holds the
role and is the one a death, stop or caught note reaches (`interrupted`); B
waits on the same session. `rx` is the client's resume count (`c->rx_got`),
`pos` the wire position. ARCH 8.8.1.1; `dec-2026-10-06-seam90-unwind-any-byte`.
Until 2026-10-06 the module modelled the frame-atomic block-through (one
reader, a boundary-guarded die-check, a fair server); that rule is now the
`BUGGY_BLOCK_THROUGH` cfg.

TLC 2026-10-06 23:36Z (`-workers 1 -deadlock -lncheck final`;
`specs/check-reader-frame.sh` pins every count, the buggy cfg's at its halt), N = 3: `reader_frame.cfg` (Safety + EventuallyUnwinds, no
server fairness) 39 distinct states; `reader_frame_delivery.cfg` (FairServerSpec:
+ FrameDelivered) 39; `reader_frame_blockthrough_fair.cfg` (the superseded rule
under a fair server -- the 2026-07-19 model's claim, a control) 34, clean.
Buggy, each counterexample read: `reader_frame_buggy.cfg` violates `NoDesync`
(41 states) -- A reads a chunk, unwinds and discards the count, B parses from 0
with the wire at 1; `reader_frame_blockthrough.cfg` violates `EventuallyUnwinds`
with Safety intact (34 states) -- A is two chunks into the frame when
interrupted, the server stops, and the trace stutters with A in its recv (the
seam-90 hang).

| Spec | Code |
|---|---|
| `Read(X)` | `kernel/9p_client.c::do_reader_recv_frame`'s two recv loops, resuming at `c->rx_got`; `rx + 1 = N` is the frame complete (`rx_got = 0`, demux) |
| `UnwindA` | the die-checks in `kernel/sched.c` `sleep_common`/`tsleep_common` (register-then-observe + prompt), the stop detour's `stop_unwinds` branch (held for the whole recv by `reader_recv_frame`), the four caught arms; `rx' = rx` is `do_reader_recv_frame`'s `incomplete:` exit |
| `ElectB` | `client_handoff_reader_locked` and every later election (`client_wait`, the send-path self-pump, `p9_client_reader_pump_ready`) |
| `BUGGY_DISCARD` | a frame-local count (the pre-loom-mc reader) |
| `BUGGY_BLOCK_THROUGH` | the deleted `thread_reader_blocks_death` guard |

Outside the model: the transport recv (each returns the bytes it copied or
none -- `srvconn_client_recv`, the pipe read; loopback and mq never sleep),
the srvconn reading role (released on every recv exit by `chan_role_release`),
tags and the dying op's flush (`9p_client.tla`, I-10), more than one frame.
Regressions: `rendez.reader_recv_unwinds_death` / `_death_sleep` /
`_caught_note`; `9p_srvconn_transport.reader_unwinds_mid_frame_death` /
`_stop` (a real SrvConn; the server stops 20 bytes into a 160-byte Rgetattr).

## tag_pool.tla — the 9P tag pool: shares, the wait for a tag, the reader applying every reply (2026-10-07; model-first)

Written before the code for `dec-2026-10-07-tag-pool` (ARCH 21.11), because
the design's central claim is liveness: a sync op that waits for a tag gets
one. One session, tags counted (`9p_client.tla` owns tag identity, I-10).
Two sync threads (fair server replies; a stop may last forever; a death
abandons with a Tflush), two async issuers (replies deferrable forever).
A chunk adds `Chunk = 2 * OpsPart` tags in the clean cfg: the headroom
argument at its tight case, as in the kernel (half of the table to ops, a
quarter to async ones; its 65535 tags are 2 * 32767 + 1). Since 2026-12-24 the
table grows, or never does (`Grow` has no fairness): both claims hold without
memory.

| Spec action | Implementation site |
|---|---|
| `Take(s)` | a sync op's `alloc_tag(s, false)` in `p9_session_send_*`, behind `client_await_frame_locked` (TP-2; ARCH 21.13) |
| `ReplySync(s)` | `demux_frame_locked` dispatching a sync reply into the op's result (TP-1) |
| `Die(s)` / `Rflush(s)` | `client_run`'s `CLIENT_WAIT_DIED` abandon (`p9_session_send_flush`) / the ownerless Rflush arm of `demux_frame_locked` |
| `Submit(a)` / `ReplyAsync(a)` | `p9_client_submit_async` (refused `-P9_E_AGAIN` past `P9_ASYNC_MAX`, TP-3) / the async arm of `demux_frame_locked` |
| `OpRoom`, `AsyncMax`, `Grow` | `share_room` in `9p_session.c`: a kind's ops in flight against its part of the table and `P9_OPS_MAX` or `P9_ASYNC_MAX`, growing the table when the part is full; a Tflush (`alloc_tag(s, true)`) skips it and takes any free entry |

| Cfg | Verdict | States |
|---|---|---|
| `tag_pool.cfg` | clean: TypeOK, TagsFit, FlushAlwaysFits; SyncProgress | 668 distinct |
| `tag_pool_buggy_no_async_cap.cfg` | SyncProgress violated (two deferred async ops hold the op share; a sync op waits forever) | 704 distinct |
| `tag_pool_buggy_waiter_applies.cfg` | SyncProgress violated (a stored reply waits on a thread that stays stopped) | 936 distinct |
| `tag_pool_buggy_no_flush_headroom.cfg` | FlushAlwaysFits violated (a death finds no tag for its Tflush) | 211 distinct (at the halt) |
| `tag_pool_buggy_whole_shares.cfg` | SyncProgress violated (shares of the whole table, memory refused: deferred async ops hold every tag there is) | 754 distinct |
| `tag_pool_buggy_whole_shares_flush.cfg` | FlushAlwaysFits violated (the same, and ops leave a Tflush none) | 374 distinct (at the halt) |

TLC 2026-12-24, `-workers 1 -lncheck final`. Checker: `specs/check-tag-pool.sh`
(verdicts by name, counts pinned). Regressions: `9p_client.full_pool_sync_op_gets_a_tag`
(part 3), `.stopped_owner_reply_frees_tag` (part 4), `.tag_table_grows` (part 1),
`.abandon_flush_fits_full_share` + `9p_session.flush_headroom_grows_table`
(`FlushAlwaysFits`), `9p_session.shares_follow_the_table` (both, in a table refused memory), `.async_share_leaves_sync_tags` + `.async_full_tag_pool_is_eagain`
(the async share).

## fid_table.tla — the 9P fid table: a walk that finds it full waits while a reply is owed, else ENFILE (2026-11-25; model-first; reworked at the round-1 audit; KClose's fairness dropped at round 2, every count unchanged; remodelled 2026-12-15 for FT-3, below)

Written before the code for `dec-2026-11-25-fid-table` (ARCH 21.12, votes
M50 + M52), because the defect is a liveness failure: one process filled a
session's fid table, exited, and no walk got a slot again (its closes' slots
stayed reserved, and nothing read their Rclunks). One session, slots counted
(`9p_client.tla` owns fid identity, I-11; `tag_pool.tla` the tags). Three sync
issuers (walk, hold at will, use, close without waiting). A reservation is
staged (built, not pushed: the sender stopped or back-pressured) or on the
wire; a staged request killed is taken back with no frame. Replies are read
only while a reader is active; a waiting walk elects itself reader and blocks
in the transport until a frame arrives. `Cap = 2`. The round-1 audit's F1 (a
waiter reading with every reservation off the wire never sees the take-back)
added the staged states and `BUGGY_PUMP_STAGED`; its F5 dropped the Loom issuer
(Loom walks run only on private sessions, where READY holds a walk back while
a slot is owed).

| Spec action | Implementation site |
|---|---|
| `Take(s)` | `p9_session_send_walk` / `_walkgetattr`'s `slot_reserve` (the slot starts `slot_unsent`), behind the slot wait in `p9_client_walk` / `p9_client_walkgetattr` |
| `WPush(s)` / `CPush(s)` | `client_push_locked`, in the hold of `c->lock` that built the frame (ARCH 21.13: `Take` and the push are one step of a blocking sender, so the model allows more than the code does), or `p9_client_submit_async`'s, then `client_frame_pushed_locked` -> `p9_session_mark_sent` (which turns the slot owed) + a progress signal |
| `WTakeBack(s)` / `CTakeBack(s)` | none of a blocking sender's since ARCH 21.13; `p9_client_submit_async` takes a refused frame back in the hold that built it (`p9_session_retract_unsent`; no signal, since nobody saw the slot taken); `KClose(s)` the closer kthread's Tclunk for the handed fid |
| `Refuse(s)` | `client_await_slot_locked`'s `P9_SLOT_FULL` -> `-P9_E_NFILE`; `BUGGY_REFUSE_AT_ONCE` = the as-built `return -1` -> `-P9_E_IO` |
| `Recv(s)` | `P9_SLOT_OWED` -> `client_pump_or_park_locked` (reader when none is active); with `P9_SLOT_STAGED` the waiter parks (`client_park_for_progress_locked`); `BUGGY_PUMP_STAGED` pumps on STAGED too |
| `ReplyWalk(s)` | `slot_bind` / `clear_outstanding` -> `slot_release` |
| `Close(s)` / `ReadClunk(s)` | `p9_client_clunk_nowait` / `_async` (send-time unbind + reserve) / the ownerless Rclunk arm of `demux_frame_locked` |
| `Use(s)` / `UseDone(s)` | any sync op on a bound fid (its thread waits, so reads) |

| Cfg | Verdict | States |
|---|---|---|
| `fid_table.cfg` | clean: TypeOK, SlotsFit, ReserveHolds; WalkProgress, Truthful, NeverShrinks (two exempt walkers: an exempt ENFILE is reachable) | 6351 distinct (FT-2's: 1002) |
| `fid_table_reserve.cfg` | clean, the same checks with one exempt walker (two that are not exempt can reach the reserve) | 4765 distinct |
| `fid_table_buggy_refuse_at_once.cfg` | WalkProgress violated (the as-built kernel: EIO whenever full, nothing read) | 6358 distinct (FT-2's: 957) |
| `fid_table_buggy_wait_no_read.cfg` | WalkProgress violated (a waiter that does not read waits on replies nobody reads) | 4797 distinct (FT-2's: 957) |
| `fid_table_buggy_pump_staged.cfg` | WalkProgress violated (a waiter reads with the only reservation staged; the take-back sends no frame) | 7015 distinct (FT-2's: 1137) |
| `fid_table_buggy_enomem_while_owed.cfg` | Truthful violated (ENOMEM for want of a chunk while a reply is owed) | 34 distinct |
| `fid_table_buggy_no_reclaim.cfg` | Truthful violated (ENFILE while the kernel parks or queues a fid it will give back) | 227 distinct |
| `fid_table_buggy_no_reserve.cfg` | ReserveHolds violated (a walk from a Proc that is not exempt takes the reserve) | 71 distinct |
| `fid_table_buggy_wait_on_tcb.cfg` | WalkProgress violated (the cap's wait at the reserve boundary: two exempt walks that overlap forever hold a walker that is not exempt; vote M95) | 6917 distinct |

**The FT-3 remodel (2026-12-15, ARCH 21.12 parts 3 to 7, votes M76/M77), before its code.** The table grows `Chunk` slots at a time up to `Cap` at the reservation (`alloc`, never shrinking); a walker's limit is `Cap`, or `Cap - Reserve` unless it is in `Exempt`; a close may PARK its fid (the dir-fid cache, the image cache: bound, charged to nobody, `parked`), and a walker with no slot reclaims them all (`Reclaim`, one pass: their Tclunks on the wire, `kclN` or `kclX` by the reclaiming walker's class, read by `KReadN`/`KReadX`). At the reserve boundary (vote M95) a walker that is not exempt waits only while a request of its class is owed or queued (`ReservedNE`, `QueuedNE`), needs one reclaim pass while it waits, its own or another walk's (`swept`, set for every waiting walk by any pass), and otherwise refuses; `AtReserve` picks `Truthful`'s weaker ENFILE clause there, and `BUGGY_WAIT_ON_TCB` restores the cap's wait, which the first clean run of this remodel showed two overlapping exempt walks can hold forever. A taken-back Tclunk is QUEUED to the closer (`kbound`, sent by `KClose` under weak fairness: FID-LIFECYCLE section 9's claim, assumed) or LEAKED when no queue entry could be had. `Grow` and `NoMem` (ENOMEM) are the chunk's two outcomes. Fairness: one strong-fairness condition over a waiter's exits (`Exit`: Take, Refuse, NoMem -- each ends the wait), weak fairness on `Grow` and `Reclaim` (the header argues why neither flickers forever with no exit enabled); one strong condition per action, 25 in all, made TLC's tableau too large to build in a 2.5 GB heap. `Truthful` is an action property on the refusals; `ReserveHolds` an invariant. Cfgs: 3 walkers, `Cap = 2`, `Chunk = 1`, `Reserve = 1`, `MaxParked = 1`, two of them exempt (`fid_table.cfg` and the cfgs built on it) or one (`fid_table_reserve.cfg`, `no_reserve`): with one exempt walker the reserve keeps the others to one slot, so an exempt walker never meets a full table; with two, only one walker is held to the reserve, so nothing can break it. A first cut with 4 walkers, `Cap = 4`, `Reserve = 2` and one exempt walker left its exempt ENFILE unreachable (a probe said so) and its liveness check unfinished after an hour (193,430 states). Reachability probes (throwaway, run beside it): ENOMEM, ENFILE at the reserve boundary, an exempt ENFILE, the table fully grown, a reclaim, a wait on a reclaimed Tclunk, a wait on the closer, a leaked fid, a boundary ENFILE while an exempt reply is owed, a boundary ENFILE with a fid parked again after the walk's pass, and a boundary wait on another such Proc's request are each reached (their `Never*` invariants or action properties violated). The per-Proc share and the account's count are outside the model: the share refuses before the table is read and waits for nothing. Code sites land with FT-3's code: `Grow` (the chunk at the reservation), `NoMem`, `Reclaim` (the dir-fid cache, then idle image entries on the session), `Park` (the hand-overs that uncharge the binder), the closer's queue counted as owed, and the class each reservation records.

The FT-3 code sites (FT-3a1 to FT-3a3, 2026-12-15):

| Spec action / term | Implementation site |
|---|---|
| `Grow(s)` | `p9_session_fid_room` -> `fid_grow` (a non-sleeping chunk under `c->lock`, at the reservation) |
| `NoMem(s)` | `p9_session_fid_room`'s `P9_SLOT_NOMEM` (no chunk, and `slot_wait` finds nothing reserved or queued) -> `-P9_E_NOMEM` |
| `Limit(s)` / `AtReserve(s)` | `slot_room`'s limit (`P9_SESSION_FIDS_MAX - P9_FID_RESERVE` for a Proc that is not exempt) / `p9_session_at_reserve` |
| `ReservedNE` / `QueuedNE` | `p9_session.n_reserved_nonexempt` (each reservation's `slot_exempt`) / `n_queued_nonexempt` (the slot's `queued_ne` bit) |
| `Park(s)` | `dev9p_close` -> `p9_client_dirfid_put` (one hold of `c->lock`: the Dev's table entry and handover PARK, the slot's `parked` bit, the binder uncharged); the last reference of a file only the image cache still keeps (`spoor_keep`, vote M110) -> `Dev.handover` -> `p9_client_fid_keep` (KEEP; the fid is given back once the image is idle) |
| `Reclaim(s)` | `client_await_slot_locked`'s pass -> the client's `reclaim` hook (`attached_reclaim` -> `dev9p_reclaim`: `image_cache_reclaim_dev`, then every parked dir fid, `p9_client_dirfid_drain`), Tclunks in the walk's class; `swept` = a pass begun since the walk asked gave a fid back (`c->reclaim_gave`). The model's pass is one step; the code's is not, so a session runs one at a time (`c->reclaiming`), and a walk is refused only once one begun since it asked has ended (`c->reclaims`); beside another walk's pass it still takes a free slot and reads an owed reply (`Take`, `Recv`). A slot held for a walk to come (`n_held_slots`) is one more bound fid here: in use, and waited for by nobody |
| `CTakeBack(s)` -> `kbound` | `p9_attached_defer_close` / the orphan sink -> handover QUEUE (the `queued` bit); a take-back of the closer's own Tclunk queues it again (`clunk_queued`) |
| `KClose(s)` | the closer's `p9_client_clunk_async_for`: its build clears the bit; a Tclunk never sent -> `p9_client_fid_unqueue` + a progress signal |
| `Queued` in `Refuse`/`Recv` | `slot_wait(s, reserved, queued)`: a queued fid alone is `P9_SLOT_STAGED` (park for the closer's push), never `FULL` |

Witnesses: `9p_fid_table.handover`, `9p_client.full_fid_reclaim_rescues_walk` (one pass at the boundary;
the control is refused at once), `9p_client.full_fid_reclaim_one_pass_at_boundary` (no second pass at the
boundary once one gave a fid back, the walk's own or another's), `9p_client.full_fid_reclaim_no_repeat`
(a pass that gave nothing back is not repeated without a wait or a park),
`9p_client.dev9p_reclaim_clunks_parked`, `image.reclaim_dev_takes_only_its_idle`,
`image.reclaim_counts_what_it_closes`, `dev9p.image_keeps_charge_while_open`.

TLC 2026-11-25, `-workers 1 -lncheck final`; the FT-3 remodel 2026-12-15 on thyla-pi (Raspberry Pi 5), the same flags. Checker: `specs/check-fid-table.sh`
(verdicts by name, counts pinned; negative control: a wrong clean pin and the
clean cfg listed as buggy each fail it). Regressions: the kernel tests
`9p_client.full_fid_*` (`full_fid_staged_slot_parks` is `BUGGY_PUMP_STAGED`'s)
and the device witness `ls-fid-table`, red on the as-built kernel.

## send_room.tla — a 9P request waits for a tag and for room before it is built (2026-12-25; model-first)

Written before the code of ARCH 21.13. One session: threads that send small and
large frames and wait for the answers, async requests that go at once or not at all
and may never be answered, a server that reads its ring in order and answers what it
has read when it likes, one reader at a time. Tags are counted (`9p_client.tla` owns
their identity, `tag_pool.tla` the shares and the memory), fid slots are
`fid_table.tla`'s.

Extended the same day by audit round 25, whose findings F1, F2 and F6 it could not show:
a reply may come in two parts (`Parts`), a note may interrupt a call, which then waits for
room for its Tflush holding its request's tag (`Noted`, `HeldBack`), and another thread may
give a tag back with no reply (`Kept`; in the code it is a fid slot).

| Spec action | Implementation site (`kernel/9p_client.c`) |
|---|---|
| `Send(t)` | `client_await_frame_locked` returns 0, then the build and `client_push_locked` in the same hold of `c->lock` |
| `Wait(t)` | the same loop with a tag or room missing: `client_pump_or_park_locked` with `room` = the frame's size when room is missing |
| `Read(t)` / `RoomFirst(t)` | `client_reply_or_need_locked`: `NEED_READ`, then `do_reader_recv_frame` with `now` until a frame is whole / `NEED_ASK` with room (`BUGGY_TO_THE_END`: a recv that blocks for the rest of a frame) |
| `Wake(t)`, `WakeAll`, `WakeRoom` | `send_progress` and `send_waiters_list`; the hook that `send_ready` files on the transport's room list |
| `Give`, `WakeGiven` | `p9_session_drop_held` or `p9_session_fid_unqueue`, then `client_send_progress_signal`: heard by a parked waiter and by one that reads and does not lack room (`BUGGY_READER_DEAF`: by the parked alone) |
| `Note(t)`, `Send(t)` from `fwant` | a caught note ends `client_wait`; `client_flush_wait`: `p9_transport_send_ready` for `P9_TFLUSH_LEN`, the build and the push in one hold, else `client_pump_or_park_locked` (`BUGGY_FLUSH_DEAF`: `room` 0) |
| `SendAsync(a)` | `p9_client_submit_async`, which takes a refused frame back in the hold that built it |
| `Leave(t)` | a death, or a stop that never ends: `client_self_dying`, `client_debug_stop_park`; from the flush wait the request's tag stays taken until its answer |

Bounds: three threads (two of them send large frames), one async request, two sends
each, a ring of 4 units, 3 tags; `torn` has 4 tags, `flush` a ring of 3, `given_back` 2 tags
of which another thread holds one, the `tight` two a ring of 2. The buggy cfgs that hang
have one send each, which is enough to show it, and so have `flush` and `torn_flush`, which are
three times the size of the others with two (`flush` holds with two as well: 444,680 distinct
states, 43 minutes on thyla-pi).
Checker: `specs/check-send-room.sh`.

| Cfg | Verdict | States |
|---|---|---|
| `send_room.cfg` | clean: TypeOK, Cleared, RingHolds, PushFits, TagsHold; SyncProgress; every reply may come in two parts | 170,671 distinct |
| `send_room_relay.cfg` | clean, with a server that answers a large request only when it has read a small one | 155,719 distinct |
| `send_room_torn.cfg` | clean, with a server that stops inside the reply to a large request until it has read a small one | 103,526 distinct |
| `send_room_flush.cfg` | clean, FlushProgress too: a call whose reply the server holds is interrupted | 29,736 distinct |
| `send_room_torn_flush.cfg` | clean, FlushProgress too: a call is interrupted whose reply comes in two parts | 35,767 distinct |
| `send_room_given_back.cfg` | clean: a tag that another thread gives back with no reply | 107,522 distinct |
| `send_room_tight_ends.cfg` | clean: a ring that one large frame fills, and competitors that stop | 110,357 distinct |
| `send_room_tight.cfg` | SyncProgress violated, as accepted (ARCH 21.13 part 7): small senders that never stop keep the large frame out | 28,299 distinct |
| `send_room_buggy_ask_apart.cfg` | PushFits violated (tag and room asked in two holds) | 1,321 distinct |
| `send_room_buggy_reply_only.cfg` | SyncProgress violated (a parked waiter that only a reply wakes) | 6,638 distinct |
| `send_room_buggy_pump_blocks.cfg` | SyncProgress violated (a reader that lacks room blocks in the transport) | 6,622 distinct |
| `send_room_buggy_to_the_end.cfg` | SyncProgress violated (a reader that lacks room blocks for the rest of a reply) | 7,443 distinct |
| `send_room_buggy_reader_deaf.cfg` | SyncProgress violated (what another thread gives back wakes the parked alone) | 7,520 distinct |
| `send_room_buggy_flush_deaf.cfg` | FlushProgress violated (the wait for a Tflush's room wakes on replies alone) | 30,384 distinct |

## net_poll.tla — net-6b (the dev9p.poll readiness bridge); rewritten for #98 (the SAMPLE/ARM split, 2026-09-28; spec-first re-enabled, model-first)

Status: **the split was modeled first (NP-2, 2026-09-28) and landed in two
halves: the servers at NP-3b, the kernel at NP-4c; the action map below
covers both.** `BUGGY_CACHE_ONLY_SAMPLE` is the model of the design before
#98: `net_poll_buggy_cache_only_sample.cfg` reaches the #98 failure in four
steps (`AdvanceTime SocketReady Scan Verdict` -- a zero-timeout poll of a
socket that was ready before the call returns 0 off an empty cache). The
design is NET-DESIGN.md 12.2's #98 amendment and ARCH 23.3, voted in
`dec-2026-09-28-poll-sample-arm-split`. NP-4a (2026-09-28) added the arm
the kernel cannot send, and the retry timer that covers its park.

A 9P socket's or pty's readiness lives in the server that holds it (netd,
ptyfs). The kernel asks with a readiness READ on the file's `ready` fid, the
offset carrying the event mask, and since #98 there are two of them, one per
job. The SNAPSHOT (`mask | P9_POLL_SNAPSHOT`) is answered at once with the
current readiness, 0 included, and is the only SAMPLE a verdict rests on. The
ARM (plain `mask`) is held until the file is ready -- the level evaluated on
arrival -- and is sent only by a poller about to park, after its hook is on
the list; its answer is a WAKE, demuxed by the per-client poll-pump kthread
(`on_complete` under `c->lock` sets a relay flag; the kthread walks the hook
list afterwards in process context, the LS-8a discipline of `cons_poll.tla`).
Every pass scans, SETTLES (waits for its snapshots), then decides. A snapshot
unanswered a fixed 1 s after it was sent is flushed, reported not ready and
counted; the call's timeout never cuts that interval short.

Before #98 the module modeled the old bridge: one deferred readiness read that
was both the sample and the wake, read back through a cache, with a monotonic
`ready`. It proved the PROBE-then-observe order (`BUGGY_LOST_READY`) and could
not see #98 at all: a monotonic level has no stale cache, and a poller that
only ever parks never has to decide from a cache. The rewrite makes `ready` a
level, adds the timed and zero-timeout poller, the snapshot, the settle, the
hung server and the collector, and keeps `BUGGY_LOST_READY` as the ARM's
obligation (hook, then ensure an arm, then park).

State universe: one poller, one socket, its server, the relay. CONSTANTS:
`HAS_TIMEOUT` (FALSE = poll(-1)), `HUNG_SERVER` (the server may stop
answering, so the fail-safe is reachable), `ARM_MAY_FAIL` (the kernel may
be unable to send the arm: no free tag, a full send ring, no memory for the
poll state), and six `BUGGY_*`. An unsendable SNAPSHOT is not modeled
separately: the kernel resends it inside its fixed 1 s, so for the settle it
is one more reason an answer is late, and `HUNG_SERVER` stands for all of
them.
`specs/check-net-poll.sh` runs every cfg of this module and of
`net_poll_teardown.tla`, judging each red cfg by the NAME of the property it
violates and printing its counterexample's actions, so a red cfg that fires by
an unintended path shows.

| Config | Flags | Checked | Result | Distinct |
|---|---|---|---|---|
| `net_poll.cfg`                              | timed | `Invariants` + `FailSafeSilent` | clean | 118 |
| `net_poll_notimeout.cfg`                    | poll(-1) | `Invariants` + `FailSafeSilent` | clean | 36 |
| `net_poll_liveness.cfg`                     | poll(-1), `Spec_Live` | `PollerEventuallyServed` | clean | 36 |
| `net_poll_liveness_timeout.cfg`             | timed, `Spec_Live` | `PollTerminates` + `PollerEventuallyServed` | clean | 118 |
| `net_poll_hung.cfg`                         | `HUNG_SERVER`, timed, `Spec_Live` | `Invariants` + `PollTerminates` | clean | 308 |
| `net_poll_failsafe_fires.cfg`               | `HUNG_SERVER`, timed | `FailSafeSilent` | violation, BY DESIGN (`Scan Hang SnapshotFailSafe`): the fail-safe is reachable | — |
| `net_poll_buggy_cache_only_sample.cfg`      | `BUGGY_CACHE_ONLY_SAMPLE`, timed | `NoFalseNotReady` | violation (the #98 path above) | — |
| `net_poll_buggy_stale_cache.cfg`            | `BUGGY_CACHE_ONLY_SAMPLE`, timed | `NoFalseReady` | violation (an answered arm's cache outlives a retract) | — |
| `net_poll_buggy_settle_cut_by_deadline.cfg` | `BUGGY_SETTLE_CUT_BY_DEADLINE`, timed | `NoFalseNotReady` | violation (`AdvanceTime SocketReady Scan SnapshotCut Verdict`) | — |
| `net_poll_buggy_gc_snapshot.cfg`            | `BUGGY_GC_SNAPSHOT`, timed | `NoFalseNotReady` | violation (`AdvanceTime SocketReady Scan GcSnapshot Verdict`) | — |
| `net_poll_buggy_lost_ready.cfg`             | `BUGGY_LOST_READY`, poll(-1) | `NoMissedNetPoll` | violation (a park with no arm) | — |
| `net_poll_buggy_edge_arm.cfg`               | `BUGGY_EDGE_ARM`, poll(-1), `Spec_Live` | `PollerEventuallyServed` | violation (the socket readies between the verdict and the arm, and the arm waits for a rise that never comes) | — |
| `net_poll_armfail.cfg`                      | `ARM_MAY_FAIL`, timed | `Invariants` + `FailSafeSilent` | clean | 155 |
| `net_poll_armfail_liveness.cfg`             | `ARM_MAY_FAIL`, poll(-1), `Spec_Live` | `PollerEventuallyServed` | clean | 55 |
| `net_poll_armfail_liveness_timeout.cfg`     | `ARM_MAY_FAIL`, timed, `Spec_Live` | `PollTerminates` + `PollerEventuallyServed` | clean | 155 |
| `net_poll_buggy_no_retry.cfg`               | `ARM_MAY_FAIL`, `BUGGY_NO_RETRY`, poll(-1) | `NoMissedNetPoll` | violation (`Scan SnapshotReply SocketReady Verdict PollerArmFails TSleepCommit`: the arm is not sent and the park has no timer) | — |

What each red cfg pins, as an obligation on the code: the verdict comes from
the snapshot, never a cache (`cache_only_sample`, `stale_cache`); the settle
is bounded by the server, never by the call (`settle_cut_by_deadline` -- the
operator's third vote); the stranded-op collector takes arms only
(`gc_snapshot`); a poller parks hooked with an arm ensured (`lost_ready`); the
server evaluates an arm's level when it ARRIVES (`edge_arm` -- NP-3's
obligation on netd and ptyfs, and one no safety invariant sees, since an arm
IS outstanding); a park no arm covers is bounded by the retry timer
(`no_retry`; `net_poll_armfail_liveness.cfg` with it violates
`PollerEventuallyServed` too, shown 2026-09-28, and TLC's coverage shows
`PollerArmFails` and `RetryTick` taken in `net_poll_armfail.cfg`).
`FailSafeSilent` holding against a server that answers is
the model's half of the runtime rule that the fail-safe counter stays zero on
every gate; that a healthy server answers within 1 s is a timing assumption
the model states and cannot check, and the runtime owns it (the counter, the
gates, a test server that defers the snapshot).

Spec action ↔ impl mapping, the server half (NP-3b): `SnapshotReply` and
the on-arrival half of `ArmReply` are `ninep::ready_answer`
(`usr/lib/ninep/src/lib.rs`), which netd's `ready` (`usr/netd/src/server.rs`,
the `FK_READY` arm of the Tread dispatch) and ptyfs's `<n>ready`
(`usr/ptyfs/src/server.rs`, `is_ready_path`) call with their level function
(`check_ready`, `ready_revents`). It asks the level once, on arrival, for a
snapshot and an arm alike -- `edge_arm`'s obligation, held by the host tests
`a_snapshot_is_answered_at_once_even_when_nothing_is_ready` and
`an_arm_sent_after_the_rise_is_answered_at_once`, each seen red with the
rule removed. A held arm's later answer is `poll_ready` (netd) and
`poll_reads` (ptyfs).

The kernel half (NP-4c; `kernel/dev9p_poll.c` unless noted):

| Spec action | Source location | Notes |
|---|---|---|
| `Scan` | `dev9p_poll_snapshot`, from `kernel/poll.c::poll_scan_one` | A Tread at offset `mask \| P9_POLL_SNAPSHOT`, count 4, through `p9_client_submit_async`; no hook. A shortage (`-P9_E_AGAIN`: no free tag, a full send ring; or no memory) leaves the slot UNSENT, and `poll_settle` resends it every `POLL_SNAP_RESEND_NS` (1 ms) -- the model's `HUNG_SERVER` stands for that lateness. |
| `SnapshotReply` (the kernel's side) | `dev9p_poll_snap_complete` | Under `c->lock` from the kthread's demux: the revents into the poller's slot, `POLL_SNAP_ANSWERED`, a wake of the poller. A 9P error is POLLERR; `-P9_E_AGAIN` means not sent and touches nothing. |
| `SnapshotFailSafe` | `kernel/poll.c::poll_settle`, the bound branch | `POLL_SNAP_BOUND_NS` (1 s) from the scan's end, never the call's deadline (`settle_cut_by_deadline`): `poll_snapshot_release` (the Tflush), `POLL_SNAP_EXPIRED`, and `poll_note_failsafe` -- `g_poll_snap_failsafes` plus a `poll: FAILSAFE` console line (the first 16), which `tools/test.sh` (and so `ci-smp-gate`) fails on. |
| `Verdict` | `kernel/poll.c::sys_poll_for_proc`, after `poll_collect` | Answers only: an EXPIRED snapshot reports 0. |
| `PollerArm` / `PollerArmFails` | `dev9p_poll_arm`, from `kernel/poll.c::poll_arm_remote` | Hook on `ps->poll_list` first, then reuse a non-terminal arm that covers the events or submit one for the union; a new arm is linked only once its submit returned 0, and a widen flushes the arm it replaces only after that. 0 = uncovered. |
| `RetryTick` | `kernel/poll.c::sys_poll_for_proc` | The park's deadline becomes `min(deadline, now + POLL_ARM_RETRY_NS)`; its expiry is a wake. |
| `ArmReply` (the kernel's side) | `dev9p_poll_arm_complete` | Under `c->lock`: `terminal` and a wake of the kthread. The bitmap is not read -- an arm is a WAKE. |
| `KthreadWalk` | `dev9p_poll_service_once` Phase 2 | `poll_waiter_list_wake` on a terminal arm's list, in process context, then the free. |
| `GcArm` | `dev9p_poll_service_once` Phase 1 | A non-terminal arm with an empty hook list is unlinked AND flushed under `g_dev9p_poll_lock` (`net_poll_teardown`'s `BUGGY_SPLIT_GC`), freed in Phase 2b. |
| `GcSnapshot` | none | Snapshots live on their own list (`g_dev9p_poll_snaps`), which the collector never walks for teardown (`gc_snapshot`); the kthread only pumps their clients. The poller releases each. |
| `Rearm` | `kernel/poll.c::poll_sweep` | As in `poll.tla`. |

The poll core's side of the settle -- where it sits in the loop, the death
unwind, the snapshot's lifetime -- is `poll.tla`'s. Tests: `dev9p.poll_*` in
`kernel/test/test_dev9p.c` run the whole path against a scripted server on the
multi-queue loopback with the live kthread -- the #98 case itself
(`snapshot_answers_at_zero_timeout`), a local fd beside a remote one, a
resent shortage, the fail-safe against a hung server, an arm's wake, the
retry timer, the widen, and cancel-at-close -- each seen red with its rule
removed.

cfgs run with `-deadlock`; the `Done` self-loop keeps a legitimate terminal
state from tripping the deadlock check. See NET-DESIGN.md §12.2 + ARCH §23.3
+ ARCH §28 I-9.

---

## net_poll_teardown.tla — #294 (the dev9p.poll readiness-op cancel-at-close; spec-first re-enabled, model-first)

Status: **spec landed model-first @bb72098; the cancel-at-close impl landed at
#294-B (`kernel/dev9p_poll.c`). `BUGGY_SPLIT_GC` added 2026-09-28 (NP-4c):
the collector's unlink and flush are one step with respect to the close.
`DyingClose` / `CloserSend` / `NO_CLOSER` added 2026-09-29 (the Tclunk closer,
`docs/FID-LIFECYCLE-DESIGN.md` section 9): a dying thread's close hands its
Tclunk to the closer threads, and `CloserSend` is weakly fair.** `net_poll.tla` proves the I-9 readiness
invariants (no missed edge) for a LIVE poller; it ABSTRACTS AWAY the layer this
module models: the readiness op's MEMORY/pin lifetime and the delivery of the
`ready`-fd Tclunk to netd (which frees the connection slot). The #294 leak lived
entirely in that abstracted-away layer -- a permanent per-connection netd
slot leak on the poll-timeout path: the readiness op pinned the `ready` Spoor, so
`dev9p_close` (which sends the slot-freeing Tclunk) could only run after the
kthread GC'd the stranded op + dropped the pin, and a real SMP race left ops
un-GC'd. The Heisenbug (heavy instrumentation hides the leak) made the model the
reliable verifier.

CONSTANT `Fix` selects the design: **Fix=FALSE** (the bug) = the op pins the
Spoor, so the Tclunk delivery hinges on `KthreadGc` firing (a liveness assumption
the buggy cfg withholds WF on -> the leak counterexample). **Fix=TRUE** (the
landed design) = the op pins a refcounted poll-state + the session, NOT the
Spoor, so the user's fd-close is the Spoor's LAST ref -> `dev9p_close` runs AT
fd-close, cancels the still-outstanding op (Tflush, under c->lock), and delivers
the Tclunk DETERMINISTICALLY (a SAFETY consequence of the close, not a liveness
assumption on the kthread).

| Config | Flags | Checked | Result |
|---|---|---|---|
| `net_poll_teardown.cfg`            | `Fix=TRUE`  | `SafetyInvariants` (TypeOk + NoUseAfterFreePs + ClunkAtMostOnce) | clean |
| `net_poll_teardown_liveness.cfg`   | `Fix=TRUE`  | `Liveness` (SlotEventuallyFreed) -- no fairness on the poll kthread; WF on `CloserSend` | clean (without WF on `CloserSend` it fails: `PollTimeout DyingClose`, the Tclunk handed over and never sent -- checked 2026-09-29) |
| `net_poll_teardown_buggy_leak.cfg` | `Fix=FALSE` | `Liveness` -- no WF on `KthreadGc` | violation (the #294 leak) |
| `net_poll_teardown_buggy_split_gc.cfg` | `Fix=TRUE`, `BUGGY_SPLIT_GC` | `Liveness` -- WF on `KthreadGcFlush` | violation (`PollTimeout KthreadGcUnlink UserClose KthreadGcFlush`: the close between the collector's unlink and its flush cancels nothing, its Tclunk is refused, and the flush clunks nothing) |
| `net_poll_teardown_buggy_no_closer.cfg` | `Fix=TRUE`, `NO_CLOSER` | `Liveness` | violation (`PollTimeout DyingClose`: a dying thread's close cannot send, its Tclunk is refused and never sent -- the design before the closer) |

Every clean cfg sets `BUGGY_SPLIT_GC = FALSE` and `NO_CLOSER = FALSE`;
`ASSUME BUGGY_SPLIT_GC => Fix`.
The collector from #294 to NP-4c WAS the split: Phase 1 unlinked under
`g_dev9p_poll_lock`, Phase 2b flushed after the unlock, so a close in between
leaked the slot through a window the atomic `KthreadGc` hid. Found reading
NP-4c, not by a failure.

Spec action ↔ impl mapping (`kernel/dev9p_poll.c` unless noted):
- `Init` (op pins ps[refcount] + session, NOT the Spoor) = `dev9p_poll_arm`
  takes `dev9p_poll_state_ref(ps)` + `p9_attached_ref(attached_owner)` under
  `g_dev9p_poll_lock`, before the submit; the priv's ps ref is `cand->refs = 1`
  in `dev9p_poll_state_get`. (Since NP-4c the op is the ARM; a snapshot never
  outlives its poller's pass, which holds the Spoor.)
- `PollTimeout` (the poll ends, op stranded) = `kernel/poll.c::sys_poll_for_proc`
  unregisters the hook; the op stays live (no Spoor pin to defer close).
- `KthreadTouchPs` (the UAF probe) = the kthread derefs `op->ps->poll_list` via
  an op it holds only (`dev9p_poll_service_once`: the GC's empty-check, the
  walk, the free).
- `KthreadGc` (collect + tear down a stranded op) = `dev9p_poll_service_once`
  Phase 1: unlink, clear `ps->op`, and `p9_client_abandon_async`, all under
  `g_dev9p_poll_lock` (g_lock -> c->lock, the submit's edge); Phase 2b
  `dev9p_poll_op_free` after the unlock. The free is not observable to the
  close, so the model folds it in.
- `KthreadGcUnlink` / `KthreadGcFlush` (BUGGY) = the pre-NP-4c split. The kernel
  test `dev9p.poll_gc_flushes_with_the_unlink` stops the kthread between its
  collect and its frees (`dev9p_poll_test_hold_gc`) and closes the file there:
  the Tclunk must go out.
- `UserClose` (Fix) = `dev9p_poll_priv_release` grabs `ps->op` from the registry
  under g_lock (whoever removes it owns the teardown), `p9_client_abandon_async`
  (clear inflight + Tflush) + `dev9p_poll_op_free`, drops the priv's ps ref; then
  `kernel/dev9p.c::dev9p_close` delivers the `ready`-fd Tclunk
  (`dev9p_clunk_fid` -> `p9_client_clunk_async`).
- `DyingClose` = the same close on a thread whose Proc is dying:
  `p9_client_clunk_async` refuses it before the build (or takes a built,
  never-sent Tclunk back) with `-P9_E_AGAIN` and the fid still bound, and
  `dev9p_clunk_fid` hands the fid to `p9_attached_defer_clunk`
  (`kernel/9p_attach.c`), which queues it with a session reference.
  `NO_CLOSER` is the path before 2026-09-28: the build unbound the fid and the
  send was refused.
  Since 2026-10-07 (`dec-2026-10-07-exit-close`, part A) it also stands for a
  close by a thread no death reaches (a kernel thread, an exit close under
  `exit_close_active`): `dev9p_clunk_fid` sends through
  `p9_client_clunk_nowait`, which takes the same -P9_E_AGAIN where it would
  wait for a tag or ring space; where it would not, the close is `UserClose`.
  Part C maps here too: a dev9p last reference (`Dev.close`, which never waits)
  with a staged write-behind run hands the fid with a close job (`p9_attached_defer_close`); the spec's fid
  is that entry, and the job's Twrites are not modelled (they precede the
  Tclunk on the same closer, so `CloserSend` still clunks each entry once).
  That is the safety half; the liveness half weakens (below).
- `CloserSend` = `closer_serve` -> `p9_client_clunk_async_for` on a
  closer thread (kproc, never dying); the entry's session reference keeps the
  client alive until it is dropped after the send. Its weak fairness is the
  closer pool's liveness: a session with pending closes is served by one
  closer, and a spare is spawned when none is idle, so a stalled server holds
  only its own session's closer (kernel test
  `p9_closer.stalled_session_holds_one_closer`). A spare whose spawn failed is
  spawned again by the next hand-off that finds no closer idle
  (`p9_closer.failed_spawn_retried_by_hand_off`), and a hand-off made while
  that spawn was failing is covered by the spawn's own retry, up to three
  attempts (`p9_closer.hand_off_inside_failed_spawn_retried`); a closer spawn
  that keeps failing (memory exhausted) is outside the fairness assumption.
  Since part C a close job's Twrites run ahead of its entry's Tclunk and
  wait for their Rwrites, so `WF_vars(CloserSend)` for that entry, and for
  every entry queued behind it on the session, also assumes the server
  ANSWERS those writes, where before it needed only the server to read. A
  server that reads and never answers holds its own session's clunks behind
  a job; by the voted design (no deadline) its hangup is the way out.

NOT modeled (caught by the kernel test `dev9p.poll_cancel_at_close`, not the
spec): the abandon's Tflush leaves the readiness oldtag `awaiting_flush`, which
`kernel/9p_session.c::any_outstanding_on_fid` counted -> the immediate
SendClunk-precondition refused the Tclunk -> the slot would leak anyway. Fix:
`any_outstanding_on_fid` excludes flushed (awaiting_flush) entries -- a cancelled
op does not block a fid op (Tflush-then-Tclunk is the standard cancel-then-close).
The model specifies "the clunk IS delivered at UserClose"; the impl had to make
the session core honor that. See `memory/bug_294_net_session_death.md` + ARCH §28
I-9 / §25.4 (the dev9p.poll row).

---

## weft.tla — Weft-1 (the capability network dataplane; spec-first re-enabled, model-first)

Status: **spec landed model-first at Weft-1; the cross-Proc share substrate
landed at Weft-2 (`burrow_share_into`) and the descriptor-ring leg
(`GuestPostDesc`/`Consume`/`DescPinnedToSnapshot`/`ActedDescValidated`) at
Weft-3 (`kernel/weft.c`); the `F_NOTIF` holder lifecycle at Weft-5; the EL0
delivery (`Init`/`Teardown` — the `share_id` registry + `SYS_WEFT_SHARE`/`MAP` +
the `dev9p_priv` binding) at Weft-6a-2 (`weft.tla` unchanged — the registry is
the model's `Init`/`Teardown` plumbing). The netd `Tweft` handler + per-flow ring
register at Weft-6b-1; the **live data drive** at Weft-6b-2 (TX:
`sys_write_weft_fastpath` → `dev9p_weft_try_write` → `p9_client_weftio(WRITE)`) +
Weft-6b-3a (RX: `sys_read_weft_fastpath` → `dev9p_weft_try_read` →
`p9_client_weftio(READ)` + netd's recv-into-ring defer) — both are the symmetric
write/read direction of the modeled `Consume` (the descriptor is a trusted
register-passed syscall arg validated by `weft_binding_validate_rw` against the
kernel-private `weft_ring_view`, so `weft.tla` is unchanged; the 4 buggy cfgs
re-ran green). The live readiness park/wake (6b-3b) + the `F_NOTIF` posting
(6b-3c) + the full native-API E2E are OWED across Weft-6b-3/6c/7.** Models the per-flow zero-copy network
dataplane (NET-THROUGHPUT.md §5; ARCH §28 I-37) and pins I-37 — the
generalization of the Loom I-29/I-30 pin to the cross-Proc SHARED PAGE + the
notification-terminal (`F_NOTIF`) multi-holder release. `loom.tla` owns the
SQ/CQ completion integrity + the submit-time pin on a kernel-local op;
`weft.tla` adds the four things the shared-page dataplane introduces above that
engine:

- **No per-op mediation** (enforcement at grant, not per-packet — the reviewer
  attack of §4.7 stated as a checkable invariant). The flow capability is
  resolved + PINNED once; every data op acts under the pin, never a
  re-resolution of the live binding.
- **The F_NOTIF multi-holder buffer lifetime** (the io_uring `ubuf_info` UAF):
  the I-30 buffer pin is held until the LAST of {netd stack, NIC DMA, peer ACK}
  releases it (the two-CQE notification-terminal, NOT op-terminal).
- **The descriptor-ring TOCTOU** (the Loom ring TOCTOU lifted to the Weft
  `{addr,len}` descriptor): the kernel acts on the validated snapshot, never a
  re-read of the shared ring slot.
- **The shared-Burrow lifetime bounded by the flow** (the #847 dual-refcount
  dropped at teardown — the `allowance.tla` `RevokedFullyCleared` analog for
  the shared page).

State universe: one flow (`active`→`torndown`), `Bufs` registered payload pages
each running `free`→`registered`→`submitted`→`snapped`→`sending`→`released`,
the F_NOTIF holder set {netd,nic,ack} per in-flight page, the #847 share refs
{guest,netd}, the flow cap pinned-at-grant vs the live (rebindable) binding.
CONSTANTS: `BUGGY_PREMATURE_RELEASE` / `BUGGY_RECHECK_PER_OP` /
`BUGGY_RING_TOCTOU` / `BUGGY_SHARE_OUTLIVES_FLOW` + `ALLOW_TEARDOWN`.

| Config | Flags | Checked | Result | Distinct |
|---|---|---|---|---|
| `weft.cfg`                           | all FALSE, `ALLOW_TEARDOWN=TRUE` | `Invariants` (13) | clean (depth 22) | 1412 |
| `weft_liveness.cfg`                  | `Spec_Live`, all FALSE           | `Invariants` + `EventuallyReleased` | clean | 1250 |
| `weft_buggy_premature_release.cfg`   | `BUGGY_PREMATURE_RELEASE=TRUE`   | `PinHeldWhileInFlight` (+ `NoInFlightReuse`) | violation (depth 6) | 50 |
| `weft_buggy_recheck_per_op.cfg`      | `BUGGY_RECHECK_PER_OP=TRUE`      | `NoPerOpMediation` (+ `ActedUnderFlowPin`) | violation (depth 5) | 16 |
| `weft_buggy_ring_toctou.cfg`         | `BUGGY_RING_TOCTOU=TRUE`         | `DescPinnedToSnapshot` (+ `ActedDescValidated`) | violation (depth 5) | 52 |
| `weft_buggy_share_outlives_flow.cfg` | `BUGGY_SHARE_OUTLIVES_FLOW=TRUE` | `ShareBoundedByFlow` (+ `NoStaleShareAccess`) | violation (depth 2) | 22 |

Spec action ↔ impl mapping (OWED — the impl lands across Weft-2..7; the planned
sites, from the spec header):

- `RebindFlowCap` ↔ a clunk + reuse / revoke-rebind of the `/net` data fid (the flow cap binding) — the `loom.tla` `UserRegister` analog.
- `Register` ↔ `SYS_LOOM_REGISTER` of a payload page within the per-flow shared Burrow (the I-30 buffer pin) — Weft-2 (cross-Proc Burrow-share) + Weft-6 (the per-flow binding). The per-flow ring registration is **Weft-6a-2**: `SYS_WEFT_SHARE` (`kernel/syscall.c::sys_weft_share_for_proc`) takes the I-30 **registration pin** (`kernel/weft.c::weft_share_register` → `burrow_ref`) + mints the kernel-scoped `share_id`; `SYS_WEFT_MAP` (`sys_weft_map_for_proc` → `weft_map_claimed`) claims it (`weft_share_claim_offered`, consume-once, and only for the Proc that made the share: WHO may claim is not modelled, `Init` takes the share as already in both, so that rule is prose and the tests `9p_srvconn_transport.weft_maps_the_servers_share` and `sys_attach_9p.claims_no_share`) and `burrow_share_into`s the ring into the guest, recording the binding in `dev9p_priv->weft`. The **netd side** that supplies the registered ring is **Weft-6b-1**: `usr/netd/src/server.rs::h_weft` (dispatched on `P9_TWEFT`) → `Net::weft_ensure(N)` lazily `SYS_BURROW_ATTACH`es the per-flow ring, writes its geometry mirror (`libthyla_rs::weft::init_ring`), and `SYS_WEFT_SHARE`s it — one ring + one `share_id` per flow, idempotent on a repeat `Tweft`; the kernel's claim then realizes the guest-side map above.
- `GuestPostDesc` / `GuestMutateDesc` ↔ the guest writes/mutates a `{addr,len}` `struct weft_desc` in the shared split-ring + release-bumps `weft_ring_hdr.prod_tail` — **Weft-3** (`kernel/weft.c`; the producer is the Weft-6 guest, exercised by `kernel/test/test_weft_ring.c::weft_post`).
- `Consume` ↔ `kernel/weft.c::weft_ring_drain` copies each in-flight descriptor to kernel memory (the snapshot) + `weft_desc_valid` bounds-validates it against the registered payload region — **Weft-3** (`DescPinnedToSnapshot` + `ActedDescValidated` realized; the `loom_drain_sq` `ksqe = sqes[i]` discipline).
- `NetdAct` ↔ the consumer reads the payload IN PLACE at the validated `out[].addr` under the flow pin (no per-op re-check) + queues the smoltcp send — the validated snapshot is **Weft-3** (`weft_ring_drain`'s `out[]`); the F_NOTIF holder-set arm (`holders := Holders`) is **Weft-5** (`kernel/weft.c::weft_notif_arm`); the **live netd in-place read + smoltcp queue is Weft-6b-2** — `usr/netd/src/server.rs::h_weftio` reads `ring_va + payload_off + off` for `len` and calls `data_send`, driven by the `Tweftio(off,len,WRITE)` the kernel write fast-path issues (`kernel/dev9p.c::dev9p_weft_try_write` validates the syscall-arg descriptor via `kernel/weft.c::weft_binding_validate_write` against the binding's `weft_ring_view` — the synchronous sibling of the descriptor-ring `Consume`, sourced from a trusted register-passed arg). The batched descriptor-ring drive (`weft_ring_drain` live via Loom) + the F_NOTIF posting are Weft-6c/6b-3.
- `HolderRelease(b, h)` ↔ netd-stack-done / NIC-DMA-done / peer-ACK, each clearing one F_NOTIF holder — **Weft-5** (`kernel/weft.c::weft_notif_clear`, clear one `WEFT_HOLDER_*` bit); the live holder events (netd stack / NIC used-ring / smoltcp ACK) are **Weft-6**.
- `ReleaseClean` ↔ the notification-terminal CQE: the pin released when the LAST holder clears — **Weft-5** (`weft_notif_clear` → `WEFT_NOTIF_RELEASE`, fired EXACTLY ONCE on the `holders → 0` transition; `ReleasePremature` has **no impl path** — `PinHeldWhileInFlight` structurally held). The buggy cfg `weft_buggy_premature_release` → `PinHeldWhileInFlight` is the durable regression. The live two-CQE POSTING (`LOOM_CQE_MORE` result + `LOOM_CQE_F_NOTIF` notification onto the flow's Loom ring) is **Weft-6**.
- `Teardown` ↔ the `/net` data fid clunk: drop BOTH #847 share refs (the Burrow frees) — **Weft-6a-2**: `kernel/dev9p.c::dev9p_close` calls `kernel/weft.c::weft_binding_release` (drops the **registration pin**, `burrow_unref`); the **guest mapping** (`mapping_count`) is reclaimed by `vma_drain` at guest exit (the Loom-ring precedent — `dev9p_close` does NOT unmap the guest, avoiding a dead-guest-pointer hazard if the fd was `handle_dup`'d to a dead child). The netd-owner-death GC of an un-claimed share is `kernel/proc.c` exit-notify → `weft_share_release_owner`. `ShareBoundedByFlow` holds: the ring frees iff both refs drop (the cross-Proc #847 count), in any order. The **netd half** of `Teardown` is **Weft-6b-1**: `usr/netd/src/server.rs::slot_unref` (the connection's only free path) `SYS_BURROW_DETACH`es netd's own ring mapping (drops netd's #847 *mapping* ref) at the last fid clunk, after `SYS_WEFT_UNSHARE` of a share that no guest claimed (the model takes the share as in both from `Init`, so the asker that dies before its answer is prose: `kernel/weft.c::weft_share_give_back` for a late Rweft, and the tests `p9_closer.late_share_goes_back` and netd's `a_share_nobody_came_for_ends_with_its_flow`) — so both the guest mapping (`vma_drain`) AND netd's mapping AND the registration pin (`weft_binding_release`) all drop, freeing the ring. The live in-flight quiesce (the desc-ring drain on teardown) is Weft-6b-2/6b-3; the focused buffer-lifetime audit is Weft-7.

The four buggy cfgs are the durable regressions for the Weft-7 focused audit
(the buffer-lifetime UAF prosecution). cfgs run with `-deadlock`; the `Done`
self-loop keeps the legitimate terminal state (flow torndown + share dropped +
no buffer admitted) from tripping the deadlock check. See NET-THROUGHPUT.md §5
+ ARCH §28 I-37.

## weft_readiness.tla — Weft-4 (the readiness ring; the single-cache-line poke)

Model-first at **Weft-4** (spec-first RE-ENABLED for Weft). The readiness ring is
the netd↔guest **wake** mechanism: the producer (netd) bumps a shared edge
counter; the consumer (guest) observes it at memory speed (the Shenango
single-cache-line poke), retiring the ~50 ms RX-wake (NET-PERF N1). It is the
**push** counterpart of `net_poll.tla`'s elicited **pull** — it *eliminates* the
probe (the edge is written straight into shared memory). A *new* I-9 surface, so
a *new* focused module (the `cons_poll.tla` / `net_poll.tla` / Loom-5 precedent:
leave the audited `weft.tla` untouched). Pins ARCH §28 **I-9** (no-lost-wake)
across the store-buffer register-then-observe.

| cfg | constants | property | result | states |
|---|---|---|---|---|
| `weft_readiness.cfg`                  | `MaxSeq=2`, `BUGGY_OBSERVE_BEFORE_ARM=FALSE` | `Invariants` | clean | 12 |
| `weft_readiness_liveness.cfg`         | `MaxSeq=2`, `Spec_Live`, FALSE | `Invariants` + `EventuallyDrained` | clean | 12 |
| `weft_readiness_buggy_lost_wake.cfg`  | `MaxSeq=1`, `BUGGY_OBSERVE_BEFORE_ARM=TRUE`  | `NoLostReadyWake` | violation | 10 |

**Action ↔ code (`kernel/weft.c`, the substrate — the live Rendez park/wake is Weft-6):**

- `ProducerEdge` ↔ `kernel/weft.c::weft_ready_signal` bumps `ready_seq` (seq-cst RMW) + publishes the mask, then reads the consumer-owned park-intent (`wait_active`, seq-cst) to decide a wakeup; never writes the consumer's words (single-writer-per-word). The seq-cst bump-then-load is the producer half of the SB barrier.
- `ConsumerProcess` ↔ `kernel/weft.c::weft_ready_observe` acquire-loads `ready_seq` (+ mask); the caller compares to its private last-seen cursor and drains in place — the lock-free fast path.
- `ConsumerPark` ↔ `kernel/weft.c::weft_ready_arm_park` publishes the park-intent (`wait_active`, seq-cst) THEN re-reads `ready_seq` (seq-cst): the consumer half of the SB barrier (register-then-observe). Returns *safe-to-park*; the actual `sleep(&rendez)` is Weft-6.
- `NoLostReadyWake` (I-9) ↔ the seq-cst store-then-load on opposite words on BOTH sides — at least one side sees the other's write, so no parked consumer is left with an unprocessed edge.
- `EventuallyDrained` (liveness) ↔ the poke wakes the parked consumer (the Weft-6 Rendez wakeup), which then drains via `weft_ready_observe`.

The `weft_readiness_buggy_lost_wake` cfg (the observe-before-arm inversion) is the
durable regression for this surface (the Weft-7 audit). Exercised by
`kernel/test/test_weft_ring.c::weft.ready_*` (the primitives over a
`burrow_share_into` page; the SB hardware reordering itself is the spec's + the
seq-cst code's proof). See NET-THROUGHPUT.md §5.2-2 / §5.4 + ARCH §28 I-9 +
`docs/reference/125-weft.md`.

## sched_tickless.tla — TI-spec (#299); model-first, impl mapping at TI-1/TI-2

The tickless idle (NO_HZ_IDLE) one-shot ARM-RACE (I-9). A **sibling** of the
audited `scheduler.tla`, not an extension: `scheduler.tla` already proves the
tickless WAKE-correctness — its `wfi`/IPI/`Wake` model never treats the periodic
tick as a wake source, and `LatencyBound` holds under exactly the IPI +
deadline-`Wake` sources tickless leans on. The arm-race needs `EnterWFI` (atomic
there) split into a register + park step + a new flag + a `NotifyWFIPeer`
precondition change, which would ripple through `scheduler.tla`'s 11 cfgs — the
`sched_oncpu`/`sched_alpha` precedent of a focused sibling. See
`docs/TICKLESS-IDLE.md` §7 + ARCH §8.6 / §8.10 / §25.2.

### Model ↔ impl

As-built (TI-2): the whole register/arm/park/restore body is the shared
`kernel/sched.c::sched_idle_park(bool tickless)`, called by `bootcpu_idle_main`
(always) + `per_cpu_main` (`tickless=timer_armed`).

- `registered[cpu]` ↔ the impl's `idle_in_wfi` flag
  (`sched_idle_park`'s `sched_set_idle_in_wfi(true)`). The "register" half of
  register-then-observe.
- `parked[cpu]` ↔ the CPU halted in WFI with the one-shot armed.
- `pending[cpu]` ↔ a runnable thread placed in this CPU's runq.
- `Register(cpu)` ↔ `sched_set_idle_in_wfi(true)` set BEFORE the arm + WFI (the
  first statements of `sched_idle_park`).
- `Park(cpu)` ↔ `timer_arm_oneshot_cnt(tickless_target_cnt(now,
  timerwait_earliest_deadline(), backstop))` + `wfi` (TI-1 primitives; the TI-2
  `sched_idle_park` arm). CORRECT: the arm runs only after `Register` set
  `idle_in_wfi`. The wake-to-running restore (`timer_arm_this_cpu()` +
  `timerwait_tick()`) is below the model's abstraction — it preserves I-17 +
  services the deadline, not part of the no-lost-wake property modeled here.
- `PlaceWork(cpu)` ↔ a peer's `ready()` / `wakeup()` placing a thread + the
  `sched_notify_idle_peer()` `IPI_RESCHED` decision keyed on `idle_in_wfi`
  (`kernel/sched.c:569`): registered ⇒ IPI ⇒ park lifted.
- `Dispatch(cpu)` ↔ `pick_next` / `Resume` running the placed thread.

### Bug class (executable counterexample)

`sched_tickless_buggy.cfg` (`BUGGY_PARK = TRUE`) ↔ `BuggyPark` = park WITHOUT
registering (arm-before-register). A peer placing work reads `idle_in_wfi =
FALSE`, sends no IPI, and the CPU stays parked with runnable work — `NoLostWake`
(~(parked ∧ pending)) VIOLATED at depth 4 (Block → BuggyPark → PlaceWork). The
register-then-observe ordering (TI-2) is what forbids it.

### TLC posture

- `sched_tickless.cfg` (clean, `BUGGY_PARK = FALSE`, 2 CPUs): `TypeOK` +
  `NoLostWake` + `ParkedImpliesRegistered` + `RunningNotParked` invariants + the
  `EventuallyRuns` liveness (WF on `Dispatch`). GREEN — 36 distinct states.
- `sched_tickless_buggy.cfg` (`BUGGY_PARK = TRUE`, 1 CPU): `NoLostWake` VIOLATED
  — the executable counterexample.

The deadline one-shot (the timed-sleeper wake) + the 100 ms backstop
(defense-in-depth vs a hypothetical dropped IPI) are ORTHOGONAL to the arm-race
and prose-validated (`docs/TICKLESS-IDLE.md` §3.1 / §4); they are deliberately
unmodeled, so the buggy cfg is a clean lost-wake counterexample rather than a
masked latency hiccup. The runtime regression (TI-2/TI-3): a deadlined sleeper
wakes on time under tickless; a cross-CPU `ready()` wakes a tickless CPU; an idle
CPU's tick count stops advancing.

## sched_deaf.tla — the word that there is work, when a CPU does not come (S29-834, S29-841, 2026-12-31)

A sibling of `sched_rebalance.tla`, whose fairness on `Dispatch` says that a kicked CPU comes. A
virtual CPU that its host does not run does not. `docs/TICKLESS-IDLE.md` 9.12.

- `where[t]` ↔ the run tree that holds waiting thread `t`; `N` while it runs; `N + 1 + p` while it lies on
  CPU `p`'s timer base with its deadline long past, whether `p` never comes or is late. Two threads.
- `marked` ↔ the peers' `idle_in_wfi`. `called[p]` ↔ `CpuSched.called` as an age: 0 is 0; 3 is over
  `SCHED_CALL_NS`; 1 and 2 are less, and 2 will be over it at the next tick.
- `Tick` ↔ `sched_tick`'s tail, `!help_late_peers(cs, cpu, now) && cpu_has_surplus_for_kick(cs, NULL)`,
  then `sched_notify_idle_peer`. `Late` ↔ `look_at_peers`; `Self` ↔ its call of an idle CPU that
  queued its thread itself. `Word` ↔ `sched_notify_idle_peer`, which passes over whom `first_call`
  refuses. `Takes` ↔ `take_over`, one queue at each tick.
- `Kick(p)` ↔ the same function from any other CPU, for work of its own.
- `Come(p, t)` ↔ the called CPU's IPI, its `sched()` and `try_steal`, once for each thread; `Rest(p)` ↔ it
  marks itself again (`mark_idle`) and parks (`sched_idle_park` looks at every queue first).
- `Turn` ↔ the busy CPU's slice ends (`sched_slice.tla`). `Wake` ↔ `select_idle_target`: one that nobody
  called, or, from a late waker, one that was called just now.
- `Serve` ↔ `note_late_peers`: `first_call` of the CPU that let the deadline pass, or
  `note_called_before` if somebody called it already. Dated back by `SCHED_LATE_NS`, that is `3` at
  once. Then `serve_late_peers`: `timer_base_expire` and `select_idle_target`.
- `Deaf` ↔ the virtual CPUs that the host does not run; `Held` ↔ those of them whose current is a
  thread, which are not marked idle, have an old `CpuSched.ran` and are not taken from.
- `owing` and `ticks` are the model's own: who was called and has not been by since, and how long it took.

Not modelled: a look that meets a held lock, which finds nothing there and changes nothing, since
nothing is remembered of it (`scheduler.a_held_lock_costs_a_look_alone`); a called CPU that finds
every lock held and rests over a waiting thread, which is called again; a called CPU that came
late itself and passes over one that was called just now (`try_steal`), which looks again in 4 ms;
a CPU that has served its deadlines and rests again between the look at its base and the note.
It counts as one that does not come until its interrupt, which is on its way, and then looks
at every queue; and that only the late CPU itself, or whoever serves it, gives a sleeper of its
base away: the model lets any waker do that, which is more.

Bug classes: `buggy_calls_again` (a deaf neighbour is called for ever, `SoonTold`) and
`buggy_own_only` (a tick asks about its own queue alone, `Fetched`), both the kernel until 2026-12-31;
`buggy_nobody_takes` (`Fetched`), `buggy_takes_first`, `buggy_hasty` (`LastResort`) and `buggy_places`
(`LeftAlone`), each one rule left out; `buggy_keeps` (`LastResort`), a call that outlives the marking;
`buggy_own_deadlines` (`Fetched`), the kernel from 2026-11-03 (C8b, a timer base for each CPU) to
2026-12-31: a sleeper waits for the CPU it lies on.

TLC (2027-01-01): the three clean cfgs hold, 7,570, 1,810 and 4,945 distinct states (`sched_deaf`,
`_held`, `_all`); each of the eight buggy ones violates what its first lines say, and asks for that
alone. `tsleep.tla` with `TickLetGo` was run on the same day, all nine cfgs as its table says.

## sched_call.tla — who may be passed over because it was called (S29-841, 2026-12-31)

One CPU that goes to sleep, and peers that have work for it.

- `pc` ↔ where that CPU is: `"out"` runs, `"half"` is between `mark_idle`'s two stores, `"own"` and
  `"others"` are the loop of `sched_idle_park` over its own queue and the peers', `"done"` has
  looked, `"asleep"` is the WFI. IRQs are masked from `"half"` to `"asleep"`, so `pending` stays.
- `Mark1`, `Mark2` ↔ `mark_idle`, at the head of the park and in `sched()` where the idle is
  picked; the thread that `Mark1` may queue is one whose slice ended (#363).
- `Place` ↔ `ready_on`'s insert and `note_call` in one hold of the lock; the IPI behind the unlock is
  sent whatever `note_call` said. Until it is, IRQs stay masked, or the caller holds a lock and owes it (`sched_call_cpus`). `Queue`, `Call`, `Send` ↔ `ready_on` on the caller's own CPU or the
  tick, `sched_notify_idle_peer`'s `first_call`, and its `send_call`. `Send` is the interrupt itself: at
  once, or when the caller lets go of its last lock. The model has any delay there.
- `Interrupt` ↔ the IPI's handler while the CPU runs a thread, or its idle between two parks: the note
  of that call stays until the next marking, and nobody has to act on it.
- `Take` ↔ `steal_from` by any other CPU, which writes nothing of the sleeper's.

Not modelled: a look that misses, because another CPU holds the lock of that queue or because a
late CPU passes over one that was called just now (`try_steal`). `NoLostWake` does not hold for
that sleep: the next tick of the CPU that has the queue calls again, or the re-poll finds it. And
`sending` may last: the model asks for no progress of the caller, which its host may stop there.

Bug classes: `buggy_keeps` (the marking does not clear the note, `OnItsWay`), `buggy_clears_late` (it is
cleared behind the looks, `NoLostWake`), `buggy_notes_late` (the note behind the IPI, `OnItsWay`).

TLC (2027-01-01): `sched_call.cfg` holds, 1,368 distinct states; the three buggy ones violate what is
said above.

## sched_rebalance.tla — TI-4a (#304) spec; impl LANDED at TI-4c (#307)

The push-on-overload rebalance leg of tickless work-conservation (ARCH §8.6 /
§8.10). A **sibling** of `sched_tickless.tla` (the `sched_oncpu`/`sched_alpha`
precedent): `sched_alpha.tla` already proves placement SAFETY under an arbitrary
target CPU (`Place` is non-deterministic), so push-PLACEMENT (place a waking
thread on an idle CPU) needs no new model; `sched_tickless.tla` proves the
idle-enter arm-race. This module captures the ONE remaining mechanism — the
busy-side push of ALREADY-QUEUED work to an idle peer, the leg the 1 kHz periodic
tick used to cover by pull-polling (its removal at TI-3 was the 2.4x boot
regression). See `docs/TICKLESS-IDLE.md` §9 (TI-4) + ARCH §8.6 / §8.10 / §25.2.

### Model ↔ impl (impl LANDED at TI-4c — `kernel/sched.c::sched_tick` + `cpu_has_surplus_for_kick`; the predicate refined 2026-12-14)

- `surplus[cpu]` ↔ `cpu_has_surplus_for_kick(cs, NULL)` (since 2026-12-14,
  operator vote M82): a thread in an INTERACTIVE/NORMAL `run_tree[]` band that
  is not `cpu_pinned` -- `try_steal`'s own predicate, found by walking past the
  pinned threads under `spin_trylock(&cs->lock)` (a held lock: no kick this
  tick). Its pre-check is the lock-free relaxed head read `cpu_has_queued_work`
  (the `sched_has_runnable_work` discipline). Until 2026-12-14 the head read WAS
  the predicate, so a pinned head counted: `buggy_pinned` below.
- `pinned[cpu]` ↔ a `cpu_pinned` thread queued in that CPU's INTERACTIVE/NORMAL
  bands (a per-CPU kthread, a pinned test thread): `cpu_has_queued_work` sees
  it, the kick's predicate and `try_steal` walk past it. `DrainPinned` is that
  CPU running it, unfair like `DrainLocally`.
- `futile` ↔ a kick whose peer's `try_steal` finds nothing to take: an IPI and a
  wake-and-repark, every busy tick under the old predicate. The model's kick is
  atomic; in the kernel a race (the work runs locally between the look and the
  IPI) can still waste one kick, never one per tick.
- `Overload(b, i)` ↔ the busy CPU's `sched_tick` tail: `if (g_sched_notify_enabled
  && t != cs->idle && cpu_has_surplus_for_kick(cs, NULL)) sched_notify_idle_peer();` —
  detects surplus + (inside the reused `sched_notify_idle_peer`) an idle peer
  (`idle_in_wfi`) and kicks it (`IPI_RESCHED`) to `try_steal`. The kick lifts the
  peer's park exactly as `sched_tickless`'s `PlaceWork` does (register-then-
  observe — `idle_in_wfi` set BEFORE the WFI under the IRQ-masked idle region).
  The migration is pull-realized (kicked peer → `try_steal`), inside
  `sched_alpha.tla`'s arbitrary-placement envelope.
- `Dispatch(i)` ↔ the kicked idle CPU's `sched()` → `try_steal` pulling the work.
- `Block`/`DrainLocally`/`Register`/`Park` ↔ the existing idle-enter + local-run
  paths. `DrainLocally` is UNFAIR: a CPU-bound producer need not yield, so the
  kick is the only GUARANTEED rebalance.
- `Pull(i, b)` (added 2026-11-20) ↔ the newidle pull in `sched_idle_park`: after
  the #363 loop, `if (g_sched_notify_enabled && sched_has_runnable_work())` one
  more `sched()` with the idle current finds nothing local and steals
  (`pick_next` NULL -> `balance_pull`); an unchanged `cs->nctxt` breaks to the
  park. `registered[i]` is the `idle_in_wfi` set at the top of the park; the
  dispatch clears it (`sched()`: `idle_in_wfi = (next == idle)`). UNFAIR and
  optional: the pull can meet a contended peer lock or pinned work, and work can
  arrive after the look, so `Park` carries no "looked first" guard and the kick
  stays the guaranteed rebalance. The envelope argument: `Pull` only clears a
  running peer's surplus and makes an unparked, unpending idle CPU run, so it
  writes neither `parked` nor `pending` -- `NoLostWake` and the register-then-
  observe obligation cannot change; where the work lands is inside
  `sched_alpha.tla`'s Steal. Its `~pending[i]` guard is faithful (a CPU with
  pushed work runs it locally: `pick_next` before `balance_pull`) but not
  discriminated here: the model holds one unit of surplus, so a pending CPU never
  coexists with stealable surplus (a guard-dropped mutant stays green). Its
  `~parked[i]` guard is: dropping it violates `ParkedImpliesRegistered` and, on
  its own, `RunningImpliesNotParked`.
- That a kick passes over a CPU which was called before, and that what was pushed onto `i` is taken by
  another CPU before `i` has come, is `sched_call.tla`'s and `sched_deaf.tla`'s.

### Bug class (executable counterexamples)

- `sched_rebalance_buggy_nokick.cfg` (`BUGGY_NO_KICK = TRUE`) ↔ `Overload`
  disabled = the TI-3 regression: a non-yielding producer's surplus strands
  forever while a peer idles. `EventuallyParallelized` (surplus ~> ¬surplus)
  VIOLATED.
- `sched_rebalance_buggy_nolift.cfg` (`BUGGY_KICK_NO_LIFT = TRUE`) ↔ the kick
  pushes work but does not lift the peer's park. `NoLostWake` (~(parked ∧
  pending)) VIOLATED — the register-then-observe obligation the kick must honor.
- `sched_rebalance_buggy_pinned.cfg` (`BUGGY_KICK_PINNED = TRUE`) ↔ the kick's
  predicate before 2026-12-14, the band head, which counts a pinned head: with
  only pinned work queued the kick still wakes a peer, which takes nothing.
  `NoFutileKick` (~futile) VIOLATED.

### TLC posture

- `sched_rebalance.cfg` (clean, 3 CPUs): `TypeOK` + `NoLostWake` +
  `PendingImpliesNotRunning` + `SurplusImpliesRunning` + `ParkedImpliesRegistered`
  + `RunningImpliesNotParked` + `PinnedImpliesRunning` + `NoFutileKick` + the
  `EventuallyParallelized` liveness (WF on `Overload` + `Dispatch`). GREEN — 153 distinct
  states (419 generated) with `pinned`; 117 distinct (295 generated) before it, 289
  generated before `Pull`, whose targets Overload + Dispatch already reach.
- `sched_rebalance_buggy_nokick.cfg` (2 CPUs): `EventuallyParallelized` VIOLATED
  (26 distinct states, 48 generated with `pinned`; 19 distinct with `Pull`, 15 before: an unfair pull may
  never fire).
- `sched_rebalance_buggy_nolift.cfg` (2 CPUs): `NoLostWake` VIOLATED (24 distinct states, depth 4).
- `sched_rebalance_buggy_pinned.cfg` (2 CPUs): `NoFutileKick` VIOLATED (24 distinct states, depth 4).
- 2026-12-14 throwaway check on the `pinned` change: `Block` without its
  `~pinned[c]` guard -> `PinnedImpliesRunning` VIOLATED (21 distinct states, depth 3).
- 2026-11-20 throwaway checks on the `Pull` change: dropping `~parked[i]` ->
  `ParkedImpliesRegistered` violated (and `RunningImpliesNotParked` with that
  invariant removed); an `OnlyProducerRuns` invariant under `BUGGY_NO_KICK` ->
  violated (`Pull` is reachable); dropping `~pending[i]` -> green (above).

The 100 ms backstop (defense-in-depth vs a dropped kick) is ORTHOGONAL and
deliberately unmodeled (as in `sched_tickless`), so `buggy_nokick` is a clean
stranded-work counterexample rather than a masked latency hiccup.

---

## fs_cache.tla — L1b (the guest-side Larder cache; close-to-open content-version coherence; spec-first re-enabled, model-first)

> **Model-first (2026-07-09).** The spec is written + TLC-green BEFORE the guest
> Larder impl (L1c-e). This section maps each action / invariant to its INTENDED
> impl site; the sites are OWED at L1c-e and this section is updated to real
> `file:line` as each lands. The Stratum companion (`si_cvers` bump; `si_gen`
> decoupled) landed at L1a-1 (`inode.tla`) + L1a-2 (the 9P wire, `server.c`).

Status: **model LANDED (L1b), TLC-green; ATTR sub-cache LANDED (L1c); DENTRY
sub-cache LANDED (L1d); PAGE sub-cache LANDED (L1e, + the cacheability gate).** Models the per-`p9_client` Larder + the `cvers`
close-to-open coherence: the open-time revalidation gate AND the own-write
write-through invalidation, interleaved on the shared client (the
invalidate-vs-serve SMP race). Proves I-38 (LARDER-DESIGN §6): a served value
never lags the current content (single-writer), no entry is trusted past its
revalidation (the gate bounds an external writer to one episode), the cache is
bounded, and a fresh write is eventually visible. Two buggy cfgs each produce a
minimal 4-state counterexample on its named invariant.

The L1c impl is `kernel/larder.{c,h}` (the substrate + attr sub-cache) hooked
into `kernel/dev9p.c`; the dentry (L1d) and page (L1e) sub-caches extend the same
owner/lock/key.

### Action → impl mapping (attr sub-cache; L1c LANDED)

| Spec action | Impl site |
|---|---|
| `Open(f)` (revalidate + populate; the `cvers` check point) | `kernel/dev9p.c::dev9p_walk_attrs` (per-component free populate, `larder_attr_install` after the walkgetattr RPC) + `dev9p_stat_native`'s miss-populate. Both ALWAYS install from the fresh RPC (revalidate-by-overwrite) — the L1c attr serve does not re-check `cvers` (that's a `Read`). The `cvers`-compare `Open` gate is used by the attr/page sub-caches (each validated by its OWN file's `cvers`); the **dentry** sub-cache (L1d) does NOT use it — a name-binding has no directory-content version to revalidate against (the parent `si_cvers` does not track dirent changes; L1d ground truth), so the dentry cache is the `Read`+`OwnWrite` subset. The `cvers` gate becomes load-bearing at the L1e page-serve. |
| `Read(f)` (serve without re-check) | `kernel/dev9p.c::dev9p_stat_native` serve fast path (`larder_attr_serve` — the base X-check re-stat storm + fstat, the biggest cheap win). Page serve at `dev9p_read` (`larder_page_serve`) is L1e (below). Both serve paths are gated on `p9_client.cacheable`. |
| `OwnWrite(f)` (bump + write-through invalidate) | `kernel/dev9p.c` `larder_attr_invalidate` at `dev9p_write` / `dev9p_wstat_native` (file) + `dev9p_create` (parent AND the child — the created qid.path may reuse a freed ino, so its stale prior-occupant attr must drop; the create path never runs `walk_attrs`) / `dev9p_rename` (both dirs) / `dev9p_unlink` (parent). |
| `ExternalWrite(f)` (out-of-band bump, no invalidate) | not an impl site — models an out-of-band Stratum mutation; the impl obligation is that `Open`'s revalidation catches it. |
| `Evict(f)` (capacity/LRU drop) | `kernel/larder.c::attr_install_slot_locked` (LRU-min victim when the bounded `LARDER_ATTR_ENTRIES` array is full; I-32). |
| `Refetch(f, fresh)` (install, evict-if-full) | `kernel/larder.c::larder_attr_install` (install `{attr, cvers}`; overwrite existing / free slot / LRU-evict). GEN-GUARDED: `larder_gen_snapshot` before the RPC, install skipped if `l->gen` changed — the impl realization of the spec's ATOMIC read-and-install (closes the populate-after-invalidate resurrection). |

### Action → impl mapping (dentry sub-cache; L1d LANDED)

The dentry sub-cache is the `Read`+`OwnWrite` SUBSET of this model (NO `Open`/`cvers`
gate — a `(parent,name)→child` binding has no directory-content version to
revalidate against; the parent `si_cvers` does not track a dirent change, verified
`stratum/src/fs/fs.c`, the L1d ground-truth correction). The "file" of the model is
the parent directory; a valid dentry is always current because own-writes
invalidate. This is exactly `fs_cache.cfg`'s single-writer regime restricted to
`{Read, OwnWrite, Evict}`.

| Spec action | Impl site |
|---|---|
| `Read(f)` (serve without re-check) | `kernel/larder.c::larder_walk_serve` (called at `kernel/dev9p.c::dev9p_walk_attrs` before the RPC): chains the dentry+attr caches under ONE lock hold. Skips the `Twalkgetattr` for a full positive run in the query form (`nc==NULL`) or a cached miss (either form). |
| `OwnWrite(f)` (write-through invalidate) | `kernel/larder.c::larder_dentry_invalidate_name` (drop ONLY the mutated `(parent, name)` binding + bump gen -- exactly the per-token `OwnWrite(f)`; siblings preserved) at `dev9p_create` / `dev9p_rename` (both endpoints) / `dev9p_unlink`. This is the SOLE dentry coherence mechanism. |
| `Refetch(f, fresh)` (install) | `kernel/larder.c::larder_dentry_install` (positive per walked component + negative on a partial/first-component miss) at `dev9p_walk_attrs`. GEN-GUARDED by the same `wga_seq0` snapshot as the attr populate. |
| `Evict(f)` (capacity/LRU drop) | `kernel/larder.c::dentry_install_slot_locked` (LRU-min victim when the bounded `LARDER_DENTRY_ENTRIES` array is full; I-32). |
| `Open(f)` / `ExternalWrite(f)` | NOT used by the dentry sub-cache (no `cvers` gate). An out-of-band dirent change is bounded by LRU / the next own-sync mutation, not a revalidation window (the documented dentry external-writer seam, LARDER-DESIGN §11). |

### Action → impl mapping (page sub-cache; L1e LANDED)

The page sub-cache is the full `Read`+`Open`+`OwnWrite` model on content tokens
keyed `(qid.path, page_index)` — a page IS a content token like an attr, so **no
spec extension**. It engages ONLY for a `cacheable` client (a proven
content-versioned FS; the gate below). The "file" of the model is the file's
content; a cached page is correct iff its `cvers` matches the file's current
content-version.

| Spec action | Impl site |
|---|---|
| `Read(f)` (serve, cvers-gated) | `kernel/larder.c::larder_page_serve` (called at `kernel/dev9p.c::dev9p_read` before the RPC, gated on `cacheable`): serve the one page containing the offset if `page.cvers == c->qid.vers` (the `Open`/close-to-open gate applied at serve — this is where the `cvers` compare is load-bearing) and `page_off < valid_len`. Copies `min(want, valid_len - page_off)` bytes out UNDER the leaf lock (a short serve the caller loops on). |
| `Open(f)` (the `cvers` revalidation) | folded into the serve above: the serve's `page.cvers == c->qid.vers` check IS the close-to-open `Open` gate. A cross-open external write bumps the reopened fid's `qid.vers` → mismatch → miss → refetch. Within a client, own-writes invalidate immediately (below), so the gate is strong. |
| `OwnWrite(f)` (write-through invalidate) | `kernel/larder.c::larder_page_invalidate` (drop EVERY cached page of the file + bump gen) at `kernel/dev9p.c::dev9p_write`, alongside `larder_attr_invalidate`. A whole-file drop (sound; per-range is a v1.x tuning). |
| `Refetch(f, fresh)` (install, evict-if-full) | `kernel/larder.c::larder_page_install` at `dev9p_read` after the RPC: install each page the read covered FROM ITS ALIGNED START (`page_start ∈ [offset, offset+got)` → `[0, valid_len)`, no hole). GEN-GUARDED by the `seq0` snapshot from the serve miss (skips a fill that raced an own-write — the resurrection close). Lazily kmallocs the slot's 4 KiB buffer (non-blocking under the leaf lock — the `l->lock → buddy` order). |
| `Evict(f)` (capacity/LRU drop) | `kernel/larder.c::page_install_slot_locked` (LRU-min victim when the bounded `LARDER_PAGE_ENTRIES`=512 table is full; I-32). The victim's buffer is REUSED (overwritten), never freed on evict; buffers free only at `kernel/larder.c::larder_destroy` (from `p9_client_destroy`). |
| `ExternalWrite(f)` (out-of-band bump) | not an impl site — the impl obligation is that the serve's `cvers` gate (`Open`) catches it at the next open (close-to-open; the accepted within-episode window). |

**The cacheability gate (not a spec action — a soundness precondition on which
mounts the model applies to).** The model assumes offset-stable, content-versioned
reads. `kernel/9p_client.c` inits `p9_client.cacheable = false`; `kernel/dev9p.c::dev9p_walk_attrs`
sets it true on a successful `Twalkgetattr` (the v1.0 proxy for a content-versioned
FS). A stream/control server (netd `/net`) answers `Twalkgetattr` ENOSYS → never
cacheable → the model never applies to it (a `/net` read is neither offset-stable
nor content-versioned, so caching it would violate `Read`). `dev9p_stat_native`
(attr) and `dev9p_read` (page) gate serve+populate on it; `dev9p_walk_attrs`'s
`larder_walk_serve` (dentry) is additionally guarded by the `wga_unsupported` latch.

### Invariant / property → obligation

| Spec name | Obligation |
|---|---|
| `NoWrongRead` (single-writer; `~bad_read`) | own-write write-through invalidation — a read never serves the guest's own stale write. `dev9p_write` MUST invalidate before returning. |
| `NoStalePastRevalidation` (the close-to-open gate) | `Open` MUST compare `cvers` and drop+refetch on mismatch — never trust a stale entry. The load-bearing coherence property (the reason spec-first is re-enabled). |
| `Bounded` (I-32 / I-38) | the Larder is LRU-capped; a hostile workload cannot grow it unbounded. |
| `CacheNeverAhead` | a cached `cvers` never exceeds the server's (populate always takes the reply's `cvers`). |
| `WriteEventuallyVisible` (liveness) | a fresh write is eventually served (the revalidation refetches). |

**Guest-side populate rule (the L1a-2 audit-F1 disposition):** the Larder is
populated ONLY from a `getattr`/`walk_attrs` qid (true `si_cvers`), NEVER from a
`readdir` qid (a link-time `si_gen` snapshot). `Read`/`Open`'s `fresh` is always
a content-version; a v1.0 impl that fed a readdir qid into the cache would break
the `MODELING ASSUMPTIONS`. Enforced in the L1c-e impl (no `dev9p_readdir`
populate) + documented in LARDER-DESIGN §3.2/§11.

### TLC posture

- `fs_cache.cfg` (single-writer; Files={f1,f2}, Capacity=1, MaxCvers=2):
  `Invariants` = `TypeOk` + `CacheNeverAhead` + `Bounded` +
  `NoStalePastRevalidation` + `NoWrongRead` (ABSOLUTE single-writer). GREEN —
  288 distinct states (TLC 2026-11-16, with the write-through in two steps;
  72 before the split).
- `fs_cache_external.cfg` (external writer): `SafetyCore` (incl.
  `NoStalePastRevalidation` — the gate holds vs an out-of-band writer). GREEN —
  852 distinct states (TLC 2026-11-16; 213 before the split). NoWrongRead
  deliberately unchecked (the accepted within-episode window).
- `fs_cache_liveness.cfg` (external writer, WF(Open)+WF(Evict)):
  `WriteEventuallyVisible`. GREEN, non-vacuous.

### FID-LIFECYCLE cached-open (the fidless open) — maps onto the EXISTING actions

The cached-open fast path (docs/FID-LIFECYCLE-DESIGN.md section 3.3;
`kernel/dev9p.c::dev9p_open_cached` + the stalk pounce-block arm) adds NO new
`fs_cache.tla` action. The forced-wire query Twalkgetattr at open IS the
modeled `Open` (the close-to-open revalidation, reading the fresh cvers); the
private per-open snapshot taken under ONE Larder lock hold at that fresh cvers
is `Open`-time `Read` of every covered page, atomically (a concurrent
`OwnWrite` invalidate either precedes -- failing the coverage -- or follows the
whole copy, exactly the spec's atomic-Open linearization the gen guard realizes
for installs); serving every read of the open from the immutable snapshot
serves open-time values, which close-to-open permits (the model constrains what
a serve may RETURN relative to the last Open, not which store it comes from).
`larder_pages_cover`/`larder_pages_snapshot` are pure readers -- the modeled
mutation surface (install/evict/invalidate) is untouched.
- `fs_cache_buggy_stale_serve.cfg`: `NoStalePastRevalidation` VIOLATED (Open
  keeps a stale entry validated) — a 4-state counterexample.
- `fs_cache_buggy_no_invalidate.cfg`: `NoWrongRead` VIOLATED (a read serves the
  guest's own stale write) — a 5-state counterexample since the write-through
  split (2026-11-16; 4 before).

### Write-behind (LARDER-DESIGN 12, G1 13) and the client's holder (vote M23, 12.6)

`StageWrite(f, o)` / `FlushClose(f, o)` are `wb_write_prepare` /
`wb_flush_locked`; `FlushClose`'s `Refetch` arm (EnableFlushPopulate) is G1's
own-page install on the err==0 full-land arm. Vote M23 (2026-11-15) named the
opens: `stage[f][o]` is one `dev9p_priv`'s run, holding the token it staged. A
`Read(f, o)` by an open with no stage of its own serves the cache only when no
other open holds a stage (the observing legs: open, read, fstat, fsync, stat by
name flush the holder first). A write-through is two steps (votes M24/M24a,
2026-11-16): `OwnWriteBegin(f, o)` is its leg (`wb_holder_flush` with
`changing`), which needs every other open's stage landed (the changing legs:
write, truncating open, wstat, Loom registration through another open land the
holder's run and drop its anchor) and pins the file (`wpend[f][o]`, the leg's
`struct wb_pin` linked in the bucket); `OwnWriteLand(f, o)` is the wire op and
its invalidate (`p9_client_write` and the attr/page drops in `dev9p_write`,
then the unpin). `StageWrite(f, o)` needs no other open's stage (one registered
holder per client and file) and no other open's pin (`wb_register` refuses an
open while a pin stands, and the leg dropped the old holder's anchor);
`FlushClose(f, o)` lands its own open's token; a refused run is
`FlushRefused(f, o)` (the next section). An open's or a stat's populate
is judged by the `Read` that serves it, so the model's read leg stands for the
open and stat legs. Two impl mechanisms are beneath the model, each pinned by a
runtime test instead: the fidless cached open's own leg (its per-open snapshot
is not modelled; `dev9p.m23_cached_open_of_a_held_file_falls_back`), and the own
install's gen guard (LARDER-DESIGN 13: `FlushClose` lands and installs in one
step, and with the pin no write lands between them, so no cfg can show the
guard; it is the impl's second layer). TLC 2026-11-18 (Files={f1,f2},
Capacity=1, MaxCvers=3, Opens={o1,o2}; the non-staging cfgs above run
Opens={o1}); every cfg as wanted (aux-gate resid/m15-tlc-fscache.sh):
- `fs_cache_wb.cfg` (EnableStaging, EnableFlushPopulate): `InvariantsWb` =
  `SafetyCore` + `NoWrongRead` + `NoLostStage` + `OneHolder`. GREEN -- 15776
  distinct states (6960 before a live holder's refused flush, 1860 before the
  write-through split).
- `fs_cache_wb_nopop.cfg` (the same without EnableFlushPopulate; the green
  control one variable from each peer cfg, which run without it): GREEN --
  15776 distinct states.
- `fs_cache_buggy_skip_staged.cfg`: `NoWrongRead` VIOLATED (the holder's own
  read misses its run).
- `fs_cache_buggy_lost_stage.cfg`: `NoLostStage` VIOLATED (a stage cleared
  without landing).
- `fs_cache_buggy_populate_unflushed.cfg`: `CacheNeverAhead` VIOLATED (the
  own-page install on a lost flush).
- `fs_cache_buggy_peer_skips_staged.cfg` (M23, audit round 4 of M15 F1):
  `NoWrongRead` VIOLATED -- open o1 stages, open o2 reads the cache (4 states).
- `fs_cache_buggy_peer_unordered.cfg` (M23): `NoWrongRead` VIOLATED -- o1
  stages, o2's write-through passes its leg and lands, o1's own read serves its
  older token (5 states: Init, stage, begin, land, read; before the split the
  trace was 4 states, which this entry once gave as 5).
- `fs_cache_buggy_peer_unordered_lost.cfg` (M23; the same with `NoWrongRead`
  left out): o1's flush lands the older token over the newer write and
  `NoLostStage` is VIOLATED (5 states: Init, stage, begin, land, flush).
- `fs_cache_buggy_skip_keeps_entry.cfg` (BUGGY_SKIP_KEEPS_ENTRY, audit round 4
  of M15 F4): `NoStalePastRevalidation` VIOLATED -- an open whose populate the
  gen guard discards keeps the entry from before it and trusts it, as
  `larder_attr_serve` (which asks no version) would serve it; an external
  writer makes that entry stale (open populate; external write; the skipped
  open keeps the stale entry validated). 26 distinct states, TLC v1.8.0
  (2026-11-23).
- `fs_cache_buggy_unpinned.cfg` (M24/M24a, audit round 5 of M15 F1; one
  variable from `fs_cache_wb.cfg`): `InvariantsWb` VIOLATED at `NoWrongRead` --
  o1's write-through passes its leg with nothing staged, o2 starts staging while
  it is in flight, the write lands, and o2's own read serves its stage under the
  newer content (5 states: Init, begin, stage, land, read). That is the model's
  symptom of the race; the stale own-page serve audit round 5 found needs the
  flush's land and install as two steps, and `FlushClose` is one, so the
  install's guard is pinned by `dev9p.m24_guard_skips_the_own_install`.

### A file's name and the reuse of a number (votes M31, M33 and M34, LARDER-DESIGN 12.6 and 13)

Audit round 8 of M15 (F3) found the model silent on what a file is: its Files
were single incarnations, while Stratum's qid.path is the inode number alone,
freed at the last unlink while opens of the file stand and given to the next
file created. A model file is now `(qid.path, generation)`: `Files` are
numbers, `gen[f]` the incarnation the number names now, and `Reuse(f)` gives a
deleted file's number to the next file created. Every open is bound to the
incarnation its fid was made on (`inc`) and named where its fid is made
(`name`, fixed for its life: round 8 F2); every holder, pin and lost-run record
is compared by `Same`. State of another generation is a deleted file's.

Audit round 9 (F1, F7) found two things that model left out. It excluded a dead
open's reads as acting "on a file the number no longer names", but `dev9p_read`
and `stat_native` look the Larder up by number: an open of a deleted file was
served the next file's own pages and attributes (F1, P1, vote M34). `Read`
admits a dead open now; every entry carries the incarnation whose content it
holds (`cache.einc`) and the name its serve compares (`cache.ename`), and
`Serves` is the impl's rule. And its records were shallow (F7): only a dead
holder's run was ever refused, `FlushClose` always landed, `Fsync` was the
report alone, and `NamesTrue`/`RecordsTrue` followed from `Mint` and the refusal
by construction. `FlushRefused` refuses a live holder's run too (it may land in
part, so the file's content takes a fresh token), and `FsyncLeg` is an fsync
answered by its own leg's refusal (vote M25); `bad_tell` and `tells` record
each arm apart, so each has its witness and its counterexample.

Audit round 10 (S-17, F2, F5) found three more. The model had no open without
a name, so every rule for one was pinned by runtime tests alone, as round 9's
F1 had been a stated exclusion: `EnableUnnamed` mints one (`Unnamed`, the
failed Tgetattr). It is served nothing, registers and stages nothing, samples
the current sequence, takes no refusal from a holder named by a generation on
its leg, and reports by number, the `"unnamed"` arm vote M35 accepted. Its
report marked the record told (F2), so a deleted file's unnamed open that found
the live file's record by number hid the loss from the live file's next opens:
it marks nothing now (`NoMisdirectedSeen`, the history flag `bad_seen`). And
`CacheOfLiveFile` held by construction (F5): the guest's own reuse drops the
entry and every install is the live incarnation's, so a serve checking one
direction passed every cfg. `ExternalReuse` reuses a number without this
session's create, the Larder keeping the deleted file's entry; there the name
check must refuse an older entry as well as a newer one. The unnamed and
external cfgs run one file: their rules are within one number, and two files
multiply the unnamed state space past a practical run (one file: 14848
distinct states, against 2870 without unnamed opens; the two-file run of the
S-17 draft was stopped at 39 million states with its queue still growing).

| Spec action / operator | Impl site |
|---|---|
| `Same(a, b)` | `kernel/dev9p.c::wb_same`, at the registry's find (`wb_reg_find_locked`), the pin's (`wb_pin_find_locked`) and the record's (`wb_loss_find_locked`). |
| `Serves(n, e)` | `kernel/larder.c::own_serves` and `attr_serves`; a page read from the server is checked by version instead (the `e->cvers == want_cvers` arm of `larder_page_serve_who`), the same test, since Stratum starts a reused number's version past the old file's. The open's side is `kernel/dev9p.c::wb_who_of`: a generation serves under it, NONE by number; an unnamed plain file is served neither (`Unnamed`; `BUGGY_UNNAMED_SERVE` serves it by number). An older generation's entry is refused as a newer one's is (`BUGGY_SERVE_OLDER` admits it; only `ExternalReuse` leaves one in place). |
| `ReadCache(f, o)` | `dev9p_read` (`larder_attr_fresh_size_who`, `larder_page_serve_who`) and `dev9p_stat_native` (`larder_attr_serve_who`), each with the open's who. The cached open has no open's name yet: it checks its hint (`larder_pages_cover_who`) by the generation the Larder's attributes hold for the leaf (by number without one), and its snapshot (`larder_pages_snapshot_who`) by the would-be open's name, on a loose session the Larder's generation at mint and on a strict one the reply's (round 10 F5). |
| `cache[f].ename` (`einc` is the model's truth) | `struct larder_page_ent`'s `own_has_gen`/`own_gen`, set by `larder_page_install_own_run` from the holder's `wb_holder_key`; `struct larder_attr_ent`'s `gen_known`/`gen`, the reply's generation. |
| `Mint(f, o)` (the name and the sample, where the fid is made) | `dev9p_walk` (a plain walk to a plain file: `wb_name_learn(p, path, true)`, one Tgetattr on the new fid asking BASIC and GEN that also fills the attribute entry (vote M36), before the walk publishes the priv; a caught note or a death fails the walk (round 9 F3); a clone that walks no name copies its source's), `walk_attrs_pass` (the Twalkgetattr's generation), `dev9p_create` (`wb_name_learn(p, path, false)`), `dev9p_open_cached` (the Larder's identity for the leaf); each then `wb_open_sample`, and `dev9p_open` samples again under the same name. With `EnableUnnamed` the Tgetattr fails and the open has no name (`DEV9P_WB_FAILED`): `wb_open_sample` gives it the current sequence. |
| `Reuse(f)` | not an impl site: Stratum's inode reuse (`si_gen` bumps; the old file's fids answer `ESTALE`). The guest's own create drops the child's Larder entry (`dev9p_create`). |
| `ExternalReuse(f)` | not an impl site: another client's or another session's create of the next file at the number. No invalidate reaches this session's Larder, which keeps the deleted file's entries; `own_serves` and `attr_serves` refuse them to the new file's opens by generation. |
| `FlushRefused(f, o)` | `wb_flush_locked`'s refused arm, for any holder: `wb_loss_record` under `wb_holder_key`, as the closer's job records a run it gives up. |
| `FsyncLeg(f, o, p)` | `dev9p_fsync`: `wb_holder_flush(..., &refused)` lands p's run and meets its refusal (recorded in `wb_flush_locked`), `wb_loss_report` catches the open up past it, and `refused` is the answer (vote M25). An unnamed open's leg takes no refusal from a named holder (`!(k.unnamed && hg[i])`, vote M35: `FsyncLeg`'s `Unnamed` guard; `BUGGY_UNNAMED_LEG_TOLD` drops it). |
| `OwnWriteDead(f, o)` | `dev9p_write`: the wire op's error goes back to the writer, then `wb_unpin`. |
| `Fsync(f, o)` | `wb_loss_report` at `dev9p_fsync` and at `dev9p_fsync_report` (the ring's FSYNC, vote M32). An unnamed key reports by number, the `"unnamed"` arm, and catches its open up but marks no record told (`if (!k.unnamed) r->seen = true`, round 10 F2: `marks`; `BUGGY_UNNAMED_MARKS_SEEN` marks). |
| `StageWrite`, `OwnWriteBegin`, `Read` (their peers under `Same`) | `wb_register` refuses only under a Same name, and an open with no name registers nothing (`wb_named`: `StageWrite`'s `name[f][o] # Unnamed`); `wb_holder_flush`'s leg skips a holder or pin of another generation (a named key matches at most one entry; an unnamed key visits every holder at the number, S-15). |

| Spec name | Obligation |
|---|---|
| `NoWrongRead` (with reuse) | a deleted file's open is never served another incarnation's own page or attribute: the serve compares the open's name with the entry's (vote M34). With `ExternalReuse` the Larder holds an older incarnation's entry too, and the comparison refuses it to a newer open (round 10 F5). |
| `CacheOfLiveFile` | definitional for the guest's own reuse (`Reuse` drops the entry, and every install is the live incarnation's). It stands for the guest's create dropping the number's attribute and pages before the new file's install (`dev9p_create`), so an entry served to a dead open is always another incarnation's; pinned by `dev9p.create_invalidates_reused_child` and `dev9p.create_invalidates_reused_child_pages`. Not checked with `ExternalReuse`, which breaks it by design (round 10 F5). |
| `NoMisdirectedLoss` (`NoMisdirectedReport`, `NoMisdirectedLeg`) | a record names its file by number and generation, and so does the open that samples and reports it, and a named open's leg reaches only its own file's holder: no fsync is told another file's loss, through its report or its own leg. An open with no name reports by number: its `"unnamed"` arm is admitted, the cost vote M35 accepted (`NeverMisToldUnnamed` shows it reachable). |
| `NoMisdirectedSeen` (round 10 F2) | a record is marked told only by an fsync of its own incarnation: its file's later opens sample past a marked record. An unnamed key marks nothing (`wb_loss_report`), pinned by `dev9p.m35_unnamed_report_marks_no_record_told`. TLC's shortest counterexample marks a deleted file's record, which takes no later opens; the harmful mark, a deleted file's unnamed open marking the live file's record, is 7 states (Init, unnamed mint, reuse, mint, stage, refuse, fsync), measured on a scratch copy with the flag narrowed to the live file's records. |
| `DeadStateSkipped` | a dead file's stage or pin never stands under a name Same as a live open's: a leg skips it, it refuses no registration. An open with no name is outside it (vote M35: its legs and pin go by number). |
| `NamesTrue`, `RecordsTrue` | definitional here (`Mint` names by `gen[f]`, a refusal records `inc[f][o]`); they keep the buggy flags honest. The obligation they stand for is the impl's, pinned outside the model: a plain walk's Tgetattr asks about the walk's own new fid (`dev9p.m33_plain_walk_names_the_file` asserts the Tgetattr's fid is the Twalk's newfid), and Stratum answers a fid whose number was reused with `ESTALE`, never the new file's generation (`h_getattr`). |
| `OneHolder` (per incarnation) | one holder per client and file; a dead holder may stand beside the new file's. |

The model's open with no name is the failed Tgetattr's (`EnableUnnamed`); its
rules are pinned at runtime too: served no own page or attribute
(`dev9p.m34_unnamed_file_misses_m34a_unnamed_dir_by_number`), registering
nothing and writing through, its legs and pin by number, taking no refusal from
a named holder, stopping every holder's buffering on a change, and marking no
record told (`dev9p.m33_unnamed_open_writes_through`,
`dev9p.m33_the_name_does_not_move`,
`dev9p.m35_unnamed_leg_takes_no_named_refusal`,
`dev9p.m35a_unnamed_change_stops_the_holder`,
`dev9p.m35_unnamed_report_marks_no_record_told`). Outside the model (its server
always reports the generation): a strict session's open, which asks no
Tgetattr, is unnamed too but samples by number (`wb_open_sample`). Pinned by
runtime tests instead: an unnamed leg visits every holder at its number
(registration is not modelled apart from staging, and `PeersClear` already asks
every Same holder clear: `dev9p.s15_unnamed_leg_visits_every_holder`,
`dev9p.s15_leg_visits_past_its_batch`, `dev9p.s15_leg_resumes_after_a_closer`);
an unnamed directory handle is served by number (vote M34a); a server that
reports no generation keeps number-only names, vote M31's allowance
(`dev9p.m33_plain_walk_names_the_file`); the record table's capacity (an
evicted record tells less, never another file's loss); and a loss racing an
open's sample, told to it as if the open came first.
The serve by name is pinned by `dev9p.m34_dead_open_no_other_files_own_page` and
`dev9p.m34_dead_open_no_other_files_attr`; the name at each mint by
`dev9p.m33_plain_walk_names_the_file`, `dev9p.m33_plain_walk_to_a_dir_asks_nothing`,
`dev9p.m33_plain_walked_holder_is_named`,
`dev9p.m33_plain_walked_open_skips_a_dead_holder`,
`dev9p.m33_clone_keeps_the_name`, `dev9p.m36_plain_walk_fills_the_larder`,
`dev9p.f3_plain_walk_note_fails_the_walk` and the `dev9p.m31_*` tests.

TLC 2026-11-18 (Files={f1,f2}, Capacity=1, MaxCvers=3, Opens={o1,o2},
MaxGen=2; the round 10 cfgs Files={f1}); all thirty-four fs_cache cfgs as
wanted (aux-gate resid/m15-tlc-fscache.sh). The twenty-six earlier ones keep
their verdicts, distinct-state counts and trace lengths through round 10:
- `fs_cache_reuse.cfg` (from `fs_cache_wb.cfg`: EnableReuse, MaxGen 0 -> 2, and
  the invariants `InvariantsReuse` adds): every one of them. GREEN -- 10544250
  distinct states (2494548 before round 9).
- `fs_cache_reuse_told.cfg`: `NeverToldReport` VIOLATED by design, the witness
  that the report tells: a live holder's run is refused and recorded, and an
  fsync of the same file is told of it (4 states: Init, stage, refuse, fsync),
  `InvariantsReuse` holding throughout.
- `fs_cache_reuse_told_leg.cfg`: `NeverToldLeg` VIOLATED by design: an fsync's
  leg meets its own file's holder's refused run and answers with it (3 states:
  Init, stage, leg).
- `fs_cache_reuse_coexist.cfg`: `NeverBothHold` VIOLATED by design, the
  witness that the new file's open holds beside the dead holder (5 states).
- `fs_cache_reuse_served.cfg`: `NeverServedReused` VIOLATED by design: after a
  reuse and the new file's populate, a new open of it can be served from the
  Larder (4 states: Init, reuse, open, mint).
- `fs_cache_buggy_number_key.cfg` (BUGGY_NUMBER_KEY, the key before M31):
  `DeadStateSkipped` VIOLATED (4 states).
- `fs_cache_buggy_number_key_told.cfg` (the same, `DeadStateSkipped` left out,
  the report's arm): `NoMisdirectedReport` VIOLATED -- a deleted file's open is
  told, by its report, the new file's refused run (6 states: Init, reuse, mint,
  stage, refuse, fsync).
- `fs_cache_buggy_number_key_told_leg.cfg` (the leg's arm): `NoMisdirectedLeg`
  VIOLATED -- a deleted file's open's leg meets the new file's holder and
  answers with its refusal (5 states: Init, reuse, mint, stage, leg).
- `fs_cache_buggy_unnamed_walk.cfg` (BUGGY_UNNAMED_WALK, before M33):
  `DeadStateSkipped` VIOLATED (4 states).
- `fs_cache_buggy_unnamed_walk_told.cfg` (the same, `DeadStateSkipped` and
  `NoWrongRead` left out): `NoMisdirectedLoss` VIOLATED -- the new file's open,
  named by number alone, holds, and a deleted file's open's leg meets it and
  answers with its refusal (5 states).
- `fs_cache_buggy_number_serve.cfg` (BUGGY_NUMBER_SERVE, the serve before M34):
  `NoWrongRead` VIOLATED -- after a reuse and the new file's populate, a deleted
  file's open is served the new file's entry (4 states: Init, reuse, open,
  read).
- `fs_cache_reuse_unnamed.cfg` (from `fs_cache_reuse.cfg`: Files {f1},
  EnableUnnamed): every invariant of `InvariantsReuse`. GREEN -- 14848 distinct
  states.
- `fs_cache_reuse_unnamed_told.cfg`: `NeverToldUnnamed` VIOLATED by design, the
  witness that an open with no name hears its own file's loss (5 states: Init,
  stage, mint, refuse, fsync).
- `fs_cache_reuse_unnamed_residue.cfg`: `NeverMisToldUnnamed` VIOLATED by
  design, vote M35's accepted cost: the new file's open with no name is told the
  deleted file's refused run by number (6 states: Init, stage, reuse, mint,
  refuse, fsync).
- `fs_cache_buggy_unnamed_serve.cfg` (BUGGY_UNNAMED_SERVE, vote M34's unnamed
  clause dropped): `NoWrongRead` VIOLATED -- a deleted file's open with no name
  is served the new file's entry (5 states: Init, mint, reuse, open, read).
- `fs_cache_buggy_unnamed_leg_told.cfg` (BUGGY_UNNAMED_LEG_TOLD, before vote
  M35): `NoMisdirectedLoss` VIOLATED -- the new file's open with no name answers
  its fsync with the refusal its leg met at the deleted file's holder (5 states:
  Init, stage, reuse, mint, leg).
- `fs_cache_buggy_unnamed_marks_seen.cfg` (BUGGY_UNNAMED_MARKS_SEEN, before
  round 10 F2): `NoMisdirectedSeen` VIOLATED. TLC's shortest: the new file's
  open with no name is told the deleted file's refused run and marks that record
  told (6 states: Init, stage, reuse, mint, refuse, fsync), a mark no later open
  reads, since a deleted file takes none. The harmful direction, a deleted
  file's open with no name marking the live file's record, is 7 states (an
  invariant restricted to it, on a scratch copy of the model).
- `fs_cache_reuse_external.cfg` (from `fs_cache_reuse.cfg`: Files {f1},
  EnableExternalReuse, `CacheOfLiveFile` left out): every invariant listed.
  GREEN -- 3375 distinct states.
- `fs_cache_buggy_serve_older.cfg` (BUGGY_SERVE_OLDER): `NoWrongRead` VIOLATED
  -- after another client's reuse of the number, the new file's open is served
  the deleted file's entry (5 states: Init, open, external reuse, mint, read).
  Without an external reuse the flag stays green: `CacheOfLiveFile` holds there,
  so no entry is older than any open's name (a scratch one-file copy of
  `fs_cache_reuse.cfg` with the flag: GREEN, 2870 distinct states).

The fifteen earlier cfgs run with `EnableReuse = FALSE`, where every open is
live and every name the same. The ones without staging keep their figures
(`fs_cache.cfg` 288, `fs_cache_external.cfg` and `fs_cache_liveness.cfg` 852
distinct states); the staging ones also refuse a live holder's flush now:
`fs_cache_wb.cfg` 15776 and `fs_cache_wb_nopop.cfg` 15776 distinct states
(6960 before round 9), and each buggy cfg its counterexample at its earlier
length.

---

## debug_stop.tla — Go IDE Stage 8a (the debugger stop/continue/step SM; spec-first re-enabled, model-first)

Spec-first re-enabled for this surface (user-directed 2026-07-14; CLAUDE.md +
docs/DEBUG-FS-DESIGN.md section 6) -- the 6th instance of re-enabling point (a).
Written + TLC-green BEFORE the 8a-1 impl. Models the stop/continue/step state
machine and its composition with the death path (#811/#68) -- an SMP wait/wake
race on the most bug-prone lineage in the tree, the class the runtime tests are
blind to (the death_wake / loom / asid / allowance precedent). Five clean cfgs
TLC-green -- `debug_stop.cfg` (Safety = NoLostStop + NoEL0AfterStopped +
ExactlyOnceResume + StopImpliesOwned + NoEL0WhileHeld + SpawnReturnsAfterBirth
+ NoEL0BornStopped [the birth two vacuous without HELD, the last without a
Spawned Thread]; PROPERTIES EventuallyAllDead
[DeathWinsOverStop] + EventuallyResumed [NoStrand] + EventuallyLaunchedDies +
EventuallyStopSettles + NoEretIntoDeath + ParkEndsOnlyInDeath) and
`debug_stop_held.cfg` (the birth hold, DEBUG-FS-DESIGN 5f: the same plus
EventuallyHoldResolved + BirthWaitReleases + HoldMonotone) and
`debug_stop_spawn.cfg` (a Thread spawned mid-run, inside a stop or out of one:
thread-model C7, F-7) and `debug_stop_flush.cfg` + `debug_stop_flush_silent.cfg`
(a Thread that sends held bytes, whose wait for the server puts a stop off:
DEBUG-FS-DESIGN 5c.8; with a server that answers, and with one that never does)
-- and 20 buggy cfgs, each a counterexample on its named
property. `specs/check-debug-stop.sh` runs all 25 and checks each verdict.

**The stop machinery LANDED at 8a-1b-beta** -- the code sites below are as-built
(the mapping was a reservation at 8a-1a). The impl faithfully realizes the model:
the park uses the audited `sleep()` register-then-observe, the resume cascade
mirrors `proc_group_terminate`'s set-before-walk (clear-before-walk here), and
the death cascade already wakes a debug-parked Thread via its `rendez_blocked_on`.
The cross-Proc mem/regs files + the unified stack are 8a-1b-gamma (not modeled --
they read a stopped frame, off the race surface).

| Config | Flag | Invariant / Property | Result | Distinct |
|---|---|---|---|---|
| `debug_stop.cfg` | all knobs FALSE (2 Threads) | `Safety` + `EventuallyAllDead` + `EventuallyResumed` + `EventuallyLaunchedDies` + `EventuallyStopSettles` + `NoEretIntoDeath` + `ParkEndsOnlyInDeath` | clean | 12830 |
| `debug_stop_held.cfg` | `HELD` (1 Thread) | the above + `EventuallyHoldResolved` + `BirthWaitReleases` + `HoldMonotone` | clean | 17330 |
| `debug_stop_spawn.cfg` | `Spawned = {t2}` (2 Threads, t2 nascent) | as `debug_stop.cfg` | clean | 24485 |
| `debug_stop_flush.cfg` | `Flushers = {t1}` (2 Threads) | as `debug_stop.cfg` | clean | 15790 |
| `debug_stop_flush_silent.cfg` | `Flushers = {t1}` + `BUGGY_SERVER_SILENT` | the same without `EventuallyStopSettles` | clean | 14310 |
| `debug_stop_buggy_park_before_die.cfg` | `BUGGY_STOP_BEFORE_DIE` | `EventuallyAllDead` | violation | 1480 |
| `debug_stop_buggy_lost_stop.cfg` | `BUGGY_OBSERVE_BEFORE_REGISTER` | `NoLostStop` | violation | 128 |
| `debug_stop_buggy_double_wake.cfg` | `BUGGY_DOUBLE_WAKE` | `ExactlyOnceResume` | violation | 720 |
| `debug_stop_buggy_strand_on_debugger_death.cfg` | `BUGGY_STRAND_ON_CLOSE` | `EventuallyResumed` | violation | 1338 |
| `debug_stop_buggy_fault_stop_ungated.cfg` | `BUGGY_FAULT_STOP_UNGATED` | `StopImpliesOwned` | violation | 4 |
| `debug_stop_buggy_stop_skips_sleeper.cfg` | `BUGGY_STOP_SKIPS_SLEEPER` | `EventuallyStopSettles` | violation | 12830 |
| `debug_stop_buggy_exitkill_ignored.cfg` | `BUGGY_EXITKILL_IGNORED` | `EventuallyLaunchedDies` | violation | 1516 |
| `debug_stop_buggy_held_runs_free.cfg` | `HELD` + `BUGGY_HELD_RUNS_FREE` | `NoEL0WhileHeld` | violation | 883 |
| `debug_stop_buggy_convert_clears_first.cfg` | `HELD` + `BUGGY_CONVERT_CLEARS_FIRST` | `NoEL0WhileHeld` | violation | 3003 |
| `debug_stop_buggy_orphan_hold_strands.cfg` | `HELD` + `BUGGY_ORPHAN_HOLD_STRANDS` | `EventuallyHoldResolved` | violation | 17872 |
| `debug_stop_buggy_birth_wait_unwoken.cfg` | `HELD` + `BUGGY_BIRTH_WAIT_UNWOKEN` | `BirthWaitReleases` | violation | 19678 |
| `debug_stop_buggy_no_death_recheck.cfg` | `HELD` + `BUGGY_NO_DEATH_RECHECK` | `NoEL0WhileHeld` | violation | 8816 |
| `debug_stop_buggy_no_death_recheck_tail.cfg` | `BUGGY_NO_DEATH_RECHECK` (2 Threads) | `NoEretIntoDeath` | violation | 124 |
| `debug_stop_buggy_birth_latch_erets.cfg` | `HELD` + `BUGGY_BIRTH_LATCH_ERETS` | `NoEL0WhileHeld` | violation | 1817 |
| `debug_stop_buggy_tail_latch_erets.cfg` | `BUGGY_TAIL_LATCH_ERETS` (1 Thread) | `NoLostStop` | violation | 679 |
| `debug_stop_buggy_latch_ends_stop.cfg` | `HELD` + `BUGGY_LATCH_ENDS_STOP` | `ParkEndsOnlyInDeath` | violation | 1817 |
| `debug_stop_buggy_spawner_latch_returns.cfg` | `HELD` + `BUGGY_SPAWNER_LATCH_RETURNS` | `SpawnReturnsAfterBirth` | violation | 133 |
| `debug_stop_buggy_spawn_at_el0.cfg` | `Spawned = {t2}` + `BUGGY_SPAWN_AT_EL0` | `NoEL0BornStopped` | violation | 244 |
| `debug_stop_buggy_call_steps_past_stop.cfg` | `Flushers = {t1}` + `BUGGY_CALL_STEPS_PAST_STOP` | `EventuallyStopSettles` | violation | 15790 |
| `debug_stop_buggy_server_silent.cfg` | `Flushers = {t1}` + `BUGGY_SERVER_SILENT` | `EventuallyStopSettles` | violation | 14310 |

Distinct counts are TLC with `-workers 1` (re-measured 2026-09-30 by
`specs/check-debug-stop.sh`). A multi-worker run stops a safety violation at a
scheduling-dependent count. The death re-check changes transitions, not the
reachable set: the clean cfg and the pre-5f model (`BUGGY_NO_DEATH_RECHECK` on,
`NoEretIntoDeath` off) both reach 12830 distinct / 65457 generated states, and `NoEretIntoDeath` is what
tells them apart. Every count moved on 2026-09-30, when the stay-stopped rule
(DEBUG-FS-DESIGN 5g) let the latch land on any live target and gave the
spawner a latch of its own (`slatch`).

| Spec action | Code site (as-built, 8a-1b-beta) | Invariant pinned |
|---|---|---|
| `TailStep` (die-check FIRST, then the stop handshake) | `arch/arm64/vectors.S` EL0-return tail: `.Lel0_return` (`bl el0_return_stop_check` AFTER `el0_return_die_check` and BEFORE `notes_deliver_at_el0_return`, whose re-pass runs both again for a stop the notes leg applies -- `tail_order.tla`) + the `0x480` IRQ slot (AFTER `el0_return_die_check`). The leg is `kernel/proc.c::el0_return_stop_check` (fast-path load, else the park loop) | `EventuallyAllDead` (DeathWinsOverStop): the die-check precedes the stop-check; the loop re-checks `group_exit_msg` (-> `thread_exit_self`) on every wake so a resume never eret-s a dying Thread. `BUGGY_STOP_BEFORE_DIE` = the leg ordered before the die-check. |
| `Acquire` / `RegisterObserve` (register-then-observe UNDER `wlock`; proceed only while no death is published; a latch at the handshake parks the Thread all the same) | `kernel/proc.c::el0_stop_park` (the loop both stop legs share; the tail's leg `el0_return_stop_check` passes `stop_park_wake_cond`) parks via `sleep_death_only(&t->debug_rendez, wake_cond, p)` -- `kernel/sched.c::sleep_common` in its death-only mode takes the per-Thread `wait_lock`, registers `rendez_blocked_on = &t->debug_rendez` + `THREAD_SLEEPING`, re-checks the cond BEFORE sleeping, and returns early only for `group_exit_msg` (`thread_group_death_pending`), never for a latch. The proceed path re-checks `group_exit_msg` (ACQUIRE) after `wake_cond` passes | `NoLostStop` (I-9): a Thread the debugger confirms is genuinely parked. `NoEretIntoDeath`: the EXITKILL release (`devproc_debug_release_cb`) terminates and THEN clears the stop, both RELEASE, so a Thread that read the cleared flag sees the terminate at the re-check. `BUGGY_NO_DEATH_RECHECK` = no re-check (`no_death_recheck_tail`). The pre-5g exits for a latch (`LatchExit`) are knobs here and on `ResumeThread`. |
| `RegisterBuggy` (observe BEFORE register, OUTSIDE the lock) | (none -- the anti-pattern the impl does NOT do; the buggy cfg only) | `BUGGY_OBSERVE_BEFORE_REGISTER` makes `NoLostStop` fail. |
| `Confirm(t)` (the delivery walk marks t confirmed-parked under `~wlock[t]`) | `kernel/devproc.c::devproc_stopscan_cb` -- walk `p->threads` under `g_proc_table_lock`, read `rendez_blocked_on == &peer->debug_rendez` under each peer `wait_lock`, confirm when `debug_stop_req` is set (the model's `sflag`) and every thread is `parked && on_cpu==false` (a job stop or a birth hold parks threads too, and neither is a debug stop). A dying target (`group_exit_msg` set) reads gone and ends the wait instead: its closer no longer parks for a stop (DEBUG-FS-DESIGN 5g), and the model's death is its Threads reaching `dead`, below this. Delivery: `kernel/proc.c::proc_debug_stop_deliver` sets the flag + `smp_resched_others()` (a broadcast reschedule IPI kicks an EL0-running peer to its `0x480` tail; targeted STOP_SGI is a v1.x optimization) | the confirm sees only a genuinely-parked Thread (mutual exclusion on `wait_lock` vs `RegisterObserve`). |
| `WakeFrom(t, s)` (single-wake latch; sources start/release/death) | `kernel/proc.c::proc_debug_resume` walk (waking only `rendez_blocked_on == &peer->debug_rendez` peers) + the `proc_group_terminate` death cascade. The per-Thread `debug_rendez` is single-waiter, and `wakeup` re-validates `r->waiter` under `r->lock`; all resume paths are serialized under `g_proc_table_lock` | `ExactlyOnceResume`: one wakeup per park. `BUGGY_DOUBLE_WAKE` = no latch (a `start` racing a `detach`/close double-wakes). |
| `ResumeThread(t)` (woken park -> re-run the tail; a wake by the latch alone, with the park's condition false and no death published, is ABSORBED: the Thread stays parked, and confirmed) | `kernel/proc.c::el0_stop_park` loop -- a woken parked Thread re-checks `group_exit_msg` (death wins) then the stop flags; returns to the tail (-> eret) only when both owners are clear and death is still unpublished. The latch's wake (`proc_interrupt_terminate_wake`) never returns the park: `sleep_death_only` re-checks and sleeps again (DEBUG-FS-DESIGN 5g) | a resume never resumes a dead Thread; death wins on the re-run. `ParkEndsOnlyInDeath`: a parked Thread ends only in a group death. `BUGGY_TAIL_LATCH_ERETS` = the latch returns the park and the tail erets with the stop set (the pre-5g leg; `tail_latch_erets`, `NoLostStop`); `BUGGY_LATCH_ENDS_STOP` = the park ends the Thread for the latch (the pre-5g birth rule; `latch_ends_stop`). |
| `BirthArrive` / `BirthMark` (the held child's head Thread reaches its birth tail; `unborn` -> `parked`, waking the spawner) | `arch/arm64/vectors.S::userland_enter_held` (the zeroed first-entry frame from `kernel/proc.c::el0_birth_frame_init`, then the birth tail, straight-line: preempt check, die-check, `el0_birth_park`, note delivery, `.Lexception_return`) + `kernel/proc.c::el0_birth_park` -> `proc_birth_hold_mark_parked_locked` under `g_proc_table_lock` (every write of the mark wakes the parent's `child_waiters`) | `BirthWaitReleases`: the arrival releases the spawner's wait. |
| `BirthLoop` / `BirthAcquire` / `BirthRegisterObserve` / `BirthResume` (the birth park: proceed only with the hold AND both stop owners clear, then only while no death is published; a latch's wake is absorbed as at the tail) | `kernel/proc.c::el0_stop_park(ctx, t, p, birth_park_wake_cond)` -- the tail's loop with a wider condition; `birth_park_wake_cond` reads the hold FIRST (ACQUIRE), then `proc_stop_requested`. A latched interrupt's wake is absorbed by `sleep_death_only`: the child stays held, and meets the note at its first checkpoint after the release (DEBUG-FS-DESIGN 5g) | `NoEL0WhileHeld` + `NoEretIntoDeath` + `ParkEndsOnlyInDeath`. `BUGGY_BIRTH_LATCH_ERETS` = the latch returns the park and the birth tail erets (`birth_latch_erets`); `BUGGY_LATCH_ENDS_STOP` = the park ends the child (`latch_ends_stop`). `BUGGY_HELD_RUNS_FREE` = the park returns at once; `BUGGY_NO_DEATH_RECHECK` = no re-check after the wake condition (`no_death_recheck`, the finding the clean held cfg made against the first draft). The re-run knob of audit round 1 (F1, a masked spin once note delivery declined a frame) retired with the old rule: the park consults no note delivery, so nothing re-runs. |
| `PostInterrupt` + `WakeFrom(t, "intr")` (an interrupt-terminate latched on any live target; its post wakes either park) | the LS-5c latch, armed on the note's commit when nothing would catch the note, and `kernel/proc.c::proc_interrupt_terminate_wake`, which wakes each peer's `rendez_blocked_on` except a Thread's own `debug_rendez`: the kernel passes a stop park by, where the model's wake reaches it and is absorbed. The absorb changes no variable, so the kernel's runs are among the model's, with steps left out (the caught note's walk and a second stop's sleeper walk skip the same way). A `sleep_death_only` sleep still absorbs any wake that reaches it (re-check, re-sleep); the note stays queued until the stop clears; the sync and birth tails then take it as the park ends, their notes leg following the stop leg (`tail_order.tla` `MeetsQueue`), and the IRQ tail and the nested parks at the next checkpoint | `ParkEndsOnlyInDeath` + `NoLostStop` (the tail) + `NoEL0WhileHeld` (the birth park). |
| `RequestStop` on a held target + `ConvertFinish` (deliver the stop, THEN clear the hold: two stores in one lock section) | `kernel/devproc.c` `DBG_RC_STOP`: `proc_debug_stop_deliver(target)` then `proc_birth_hold_convert_locked(target)` (which leaves the hold standing when no stop is pending), under `g_proc_table_lock` | `NoEL0WhileHeld`: the park's hold-first read sees at least one of them. `BUGGY_CONVERT_CLEARS_FIRST` = the other order. A dying target takes no stop in the kernel (`proc_debug_stop_deliver` refuses it, so the conversion leaves the hold standing, and the held child dies at a death check: the birth park's once it has parked, or the birth tail's, before the park, while it is still loading); `RequestStop` and `FaultStop` carry no `~gflag` guard, so the refusal only removes runs (DEBUG-FS-DESIGN 5g). |
| `StartRelease` + `ReleaseSlot`'s detach branch (RELEASE: clear the hold, THEN the resume's wake) and the implicit close (KEEPS the hold) | `kernel/devproc.c` `DBG_RC_START` and the explicit `detach` in `devproc_debug_walk_cb`: `proc_birth_hold_release_locked` then `proc_debug_resume`; `devproc_debug_release_cb` (the ctl fd closing without detach) leaves the hold | `EventuallyHoldResolved`; `licensed` only on a deliberate release (`NoEL0WhileHeld`). |
| `SpawnerScan` / `SpawnerWakeUp` (the synchronous held spawn) | `kernel/syscall.c` spawn body -> `kernel/proc.c::spawn_await_birth` -> `await_child_release` (the vfork park generalized, on `child_waiters`) with `spawn_birth_released` (the child parked, released, not ALIVE, or gone) | `BirthWaitReleases`. `BUGGY_BIRTH_WAIT_UNWOKEN` = clearing the hold does not wake the spawner. |
| `PostSpawnerInterrupt` / `SpawnerLatchReturn` (the spawner's own latch while it waits: the ghost `slatch`) | `kernel/proc.c::await_child_release` sleeps in `sleep_death_only`, so the spawner's latch returns neither `spawn_await_birth` nor the vfork suspend (`cow.tla` has no interrupts; `birth_hold.birth_wait_survives_latch` is the shared park's witness) | `SpawnReturnsAfterBirth`. `BUGGY_SPAWNER_LATCH_RETURNS` = the wait returns on the latch, as a plain sleep's `SLEEP_INTR` made it (`spawner_latch_returns`). |
| `SpawnerDie` (the orphan rule) | `kernel/proc.c::proc_become_zombie_locked` -> `proc_launcher_rule_locked`, before the reparent: every ALIVE child whose hold is still set is `proc_group_terminate`d ("launcher exited"). The same walk ends every confined child (`proc_confined`, `docs/BROWSER-IPC-DESIGN.md` 10.2). The model has no confined Proc, so that arm is outside it: a confined child takes the same terminate whatever its hold is, and `spawn_root.ends_with_its_parent` is its test | `EventuallyHoldResolved`. `BUGGY_ORPHAN_HOLD_STRANDS` = no rule. |
| `MarkExitkill` (the `exitkill` verb -> mark a launched target die-with-launcher; 5d) | `kernel/devproc.c`: the `exitkill` ctl verb (`devproc_debug_walk_cb` / `CTL_VERB_EXITKILL`) sets `target->debug_exitkill = true`, owner-gated (`target->debug_owner == c`, under `g_proc_table_lock`). Ambush: `pkg/proc/native/proc_thylacine.go::Launch` sends it after attach+stop; `Attach` does not | (the mark; the invariant it feeds is `EventuallyLaunchedDies` on `ReleaseSlot`). |
| `ReleaseSlot` (detach / ctl-fd close / debugger death -> resume, OR terminate a launched target) | `kernel/devproc.c`: the `detach` verb branch (`devproc_debug_walk_cb`, which CLEARS `debug_exitkill` -> resume) + the ctl-fd close hook (`devproc_close` -> `devproc_debug_release_cb`, incl. #68/#926 close-at-exit) clear `debug_owner`; the close hook branches on `debug_exitkill`: an `exitkill`-marked ALIVE target is `proc_group_terminate`d (5d, the EXITKILL refinement -- the #811 cascade wakes the debug-parked threads to die at the die-check), else `proc_debug_resume` (clear the stop + wake all parked) | `EventuallyResumed` (NoStrand) for an attached target + `EventuallyLaunchedDies` for a launched one: the handle-lifetime-tied slot resumes-OR-terminates the target on release. `BUGGY_STRAND_ON_CLOSE` = the release neither clears the stop nor wakes; `BUGGY_EXITKILL_IGNORED` = a launched target is resumed (orphaned) instead of terminated. |
| `SetGflag` / the death legs | `kernel/proc.c::proc_group_terminate` (the set-once `group_exit_msg`) + `el0_return_die_check` | death completes even against a live debugger holding a stop (the death cascade wakes debugger-parked Threads via `rendez_blocked_on`). |
| `Spawn(t)` (a running Thread spawns `t`, refused once the group is dying; `t` is born at the tail, its first entry, and the ghost `born` records it when a stop stands) | the spawn arms (`kernel/syscall.c::sys_thread_spawn_handler`, the clone arm, `rfork`) refuse a dying Proc (`group_exit_msg`) before `proc_thread_admit` decides exactly; the new Thread's frame is built at its kstack top (`kernel/thread.c::thread_alloc_user` / `thread_alloc_forked` via `thread_first_frame` + `kernel/proc.c::el0_birth_frame_init`), and its first switch-in lands in `arch/arm64/vectors.S::thread_user_trampoline`, which takes `.Lel0_return`. An exec thunk's `userland_enter` builds the same frame and takes the same tail | `NoEL0BornStopped`: a Thread born while a stop stands runs no EL0 instruction before the stop clears. `BUGGY_SPAWN_AT_EL0` = the pre-C7 first entry, which erets straight from registers and meets the stop only at its first trap (`spawn_at_el0`). Runtime: `first_entry.spawn_into_stop_parks` (a thread spawned into a job-stopped Proc parks on a fresh frame at its entry; the control, with no stop, faults at the unmapped entry) and `first_entry.exec_into_stop_parks` (`/hello` exec'd with a stop pending parks at its entry; with none it exits 0). |
| `EnterFlush` / `FlushAnswered` / `FlushDies` (a wait for the server that puts a stop off, and its two ends) | `kernel/dev9p.c::wb_flush_try_locked` sets `Thread.stop_held` around `wb_write_run`; `kernel/proc.c::thread_stop_requested` answers no for such a thread at the `sleep` / `tsleep` detours and in `client_stop_pending`. The stop's wake finds it and it sleeps on: no step here. A death ends the sleep (`thread_die_pending`). Fairness of `FlushAnswered` is the assumption that the server answers | `EventuallyStopSettles` with that answer; `EventuallyAllDead` without it (`debug_stop_flush_silent`). Runtime: `rendez.a_held_stop_parks_no_sleep`, `p9_closer.a_stop_waits_for_the_flush` |
| `NextStep` (between two flushes of one call) | `kernel/syscall.c::spoor_rw_user`: behind each step `thread_stop_requested` -> `proc_stop_sleeper_park`, then the death check. The park is the tail's here, as for a sleeper | `BUGGY_CALL_STEPS_PAST_STOP` = the loop as it was before audit round 56C. Runtime: `sys_prw.a_long_call_parks_for_a_stop` |

Pre-commit gate: `debug_stop.cfg` + `debug_stop_held.cfg` + `debug_stop_spawn.cfg` + `debug_stop_flush.cfg` + `debug_stop_flush_silent.cfg`
clean GREEN + all 20 buggy cfgs confirmed (`specs/check-debug-stop.sh`), on any change to the
EL0-return tail stop leg (`el0_return_stop_check`), the shared park loop
(`el0_stop_park`, its register-then-observe `sleep_death_only` on
`debug_rendez` and its death re-check), the death-only sleep itself
(`sleep_common`'s `SLEEP_UNWIND_DEATH` mode, `thread_group_death_pending`), the
stop-delivery cascade (`proc_debug_stop_deliver`), the resume cascade
(`proc_debug_resume`), the ctl-fd-close resume (`devproc_close`), the birth
park (`userland_enter_held`, `el0_birth_park`, `birth_park_wake_cond`), the
first entries (`thread_user_trampoline`, `userland_enter`, `thread_first_frame`,
`el0_birth_frame_init`, and the spawn arms' dying-Proc refusals), the
hold's writers (`proc_birth_hold_*_locked`), the STOP / START / detach handling
of the hold, the birth wait (`spawn_await_birth`, `await_child_release`), or
the orphan rule, or to the park predicate (`proc_stop_requested` and its death
gate, `thread_stop_requested` and whoever sets `Thread.stop_held`, the park between two steps of `spoor_rw_user`, the tail's `proc_stop_owned`) and the walks that pass a stop park by
(`proc_interrupt_terminate_wake`, `proc_caught_note_wake`,
`proc_stop_wake_sleepers_locked`). Both parks' answer to a latched interrupt is
modelled (2026-09-30, DEBUG-FS-DESIGN 5g): the wake is absorbed, and the note
waits until the stop clears (where the Thread then meets it is `tail_order.tla`'s,
below, whose gate a change to the tails' leg order also runs). `ParkEndsOnlyInDeath`
and `SpawnReturnsAfterBirth` restate the clean model's own guards, so the clean
run cannot fail them: each earns its place by the buggy cfg that puts a pre-5g
exit back and violates it, and the kernel tests hold the code to it. The model
has no note delivery and no closer, so what a Thread does with its latch once it
runs again, and a dying Proc's exit close, are the tests' to show
(`rendez.death_only_*`, `rendez.stopped_sleeper_holds_latch`,
`rendez.{latch,stop}_wake_skips_stop_park`, `rendez.exit_close_*`,
`birth_hold.birth_wait_survives_latch`, `birth_hold.held_spawn_death_wins`,
`devproc.debug_stop_start_resume` (f), debug-probe's intr leg and held leg 4,
and jc-probe's `killst` rung, where a killed job-stopped child holding a staged
9P write is reaped with no resume). A compute-bound Thread meets the
note only at a syscall's tail -- the IRQ tail delivers no notes, a seam shared
by every running Thread. The model's death = `group_exit_msg` (the hard, N-4
path), which the loop handles airtight.

## debug_step.tla — Go IDE Stage 8a-2b (the single-step machine; spec-first, model-first)

A SIBLING of `debug_stop.tla` (NOT an extension -- `debug_stop`'s 4 buggy cfgs
are the landed gate, and a breakpoint-fired stop is trigger-agnostic so it reuses
that machinery unchanged). The ONLY genuine protocol growth in 8a-2 is the STEP:
a `step` resumes a stopped Thread for AT MOST ONE EL0 instruction (none when the
resume meets a note with a handler, DEBUG-FS-DESIGN 5.5), then re-parks;
the death composition rides the SAME tail die-check-first (the loom_multishot /
loom_order sibling precedent). Landed model-first at **8a-2b-alpha**; the impl
sites landed at **8a-2b-2**.

| cfg | knob(s) | checks | outcome | distinct |
|---|---|---|---|---|
| `debug_step.cfg` | all knobs FALSE (2 Threads) | `Safety` (StepExactlyOne) + `EventuallyAllDead` + `StepEventuallyReparks` | clean | 146 |
| `debug_step_buggy_runs_free.cfg` | `BUGGY_STEP_RUNS_FREE` | `Safety` | violation (StepExactlyOne) | 33 (`-workers 1`) |
| `debug_step_buggy_death_lost.cfg` | `BUGGY_STEP_DEATH_LOST` | `EventuallyAllDead` | violation | 146 |

| Spec action | Code site | Invariant pinned |
|---|---|---|
| `RequestStep(t)` (arm a step, wake to the tail) | the `step` ctl verb (`kernel/devproc.c`) -> a per-Thread step-armed flag + the debug-rendez wake (`proc_debug_resume`-shaped) | -- |
| `Tail(t)` (die-check FIRST, then arm SS or re-park) | `kernel/proc.c::el0_return_stop_check` -> `el0_stop_park`: after the die-check, a park left with the step armed sets `SPSR.SS` in the resumed frame (`MDSCR.SS` is the per-thread debug state `hwdebug.c` loads), else it re-parks. On the synchronous tail the notes leg follows, and a note with a handler clears `SPSR.SS` again, so that step runs no instruction and reports at the handler's entry (DEBUG-FS-DESIGN 5.5; beneath this model, which has no notes) | `EventuallyAllDead` (death wins over a step); the die-check-first ordering. `BUGGY_STEP_DEATH_LOST` = the SS EC auto-continues bypassing the tail die-check. |
| `StepExec(t)` (one EL0 instruction -> SS EC -> tail) | `arch/arm64/exception.c` EC 0x32 (software step) route -> return to the EL0-return tail (re-park); `arch/arm64/hwdebug.c` the SS-machine arm/disarm + the step-over-breakpoint dance (disable the bp E-bit, step, re-enable) | `StepExactlyOne` (one instruction per step window). `BUGGY_STEP_RUNS_FREE` = the SS EC never re-traps (the SPSR.SS/MDSCR.SS stuck/missing-re-trap family). |
| `SetGflag` / `DeathWake` | `kernel/proc.c::proc_group_terminate` + the death cascade (unchanged from `debug_stop`) | death completes even against a step in flight. |

Pre-commit gate (from 8a-2b-2): `debug_step.cfg` clean GREEN + the 2 buggy cfgs
confirmed, on any change to the step arm/re-park (`el0_return_stop_check` step
leg), the SS-machine (`hwdebug.c`), or the EC 0x32 route (`exception.c`).

## tail_order.tla — the EL0-return tails' leg order (operator vote 2026-10-05, "Stop before notes"; DEBUG-FS-DESIGN 4.2, 5.5, 5g)

A companion to `debug_stop.tla`, which verifies the park itself and has no note
delivery. This model abstracts the park to one step (death if the group is
dying; hold while a stop owner or the birth hold is set; proceed otherwise) and
checks where the tails call it: the die-check, the stop leg, the notes leg, and
the notes leg's re-pass for a stop it applies, all inside one budget. It landed
with the tail-order chunk's audit round 1 (F6: the re-pass was outside every
model, and the debug row's model gate reads on any change to where a park is
called).

| cfg | knob(s) | checks | outcome | distinct (`-workers 1`) |
|---|---|---|---|---|
| `tail_order.cfg` | none; DEPTH 3 | `TypeOK` + `MeetsQueue` + `NoEretUnderOwnStop` + `StopsBeforeHandler` + `TailEnds` + `RunMeets` | clean | 74016 |
| `tail_order_birth.cfg` | `BIRTH` | the same | clean | 109324 |
| `tail_order_buggy_notes_first.cfg` | `BUGGY_NOTES_FIRST` | the invariants | violation (`MeetsQueue`) | 5650 |
| `tail_order_buggy_birth_notes_first.cfg` | `BUGGY_NOTES_FIRST` + `BIRTH` | the invariants | violation (`MeetsQueue`, on the birth tail) | 3390 |
| `tail_order_buggy_no_repass.cfg` | `BUGGY_NO_REPASS` | the invariants | violation (`NoEretUnderOwnStop`) | 870 |
| `tail_order_buggy_budget_first.cfg` | `BUGGY_BUDGET_FIRST` | the invariants | violation (`NoEretUnderOwnStop`) | 8213 |
| `tail_order_buggy_stop_in_line.cfg` | `BUGGY_STOP_IN_LINE` | the invariants | violation (`StopsBeforeHandler`) | 2011 |
| `tail_order_buggy_no_budget.cfg` | `BUGGY_NO_BUDGET` | the invariants + `TailEnds` | violation (`TailEnds`; the invariants hold) | 27072 |
| `tail_order_buggy_irq_no_notes.cfg` | `BUGGY_IRQ_NO_NOTES` | `TypeOK` + `RunMeets` | violation (`RunMeets`; `MeetsQueue` fires first when it is on) | 40748 |

The counts are `-workers 1 -lncheck final` (`specs/check-tail-order.sh`). They
rose on 2026-10-12, when the model gained the IRQ entry (`IrqEnter`, the `irq`
variable), and again on 2026-12-26, when a default stop began to go before the
notes ahead of it (`Picks`), a caught note to be delivered over a stop and a
terminating note, a one-shot handler to park for a stop that its delivery lets
out, and a terminating note to be held behind a frame; the verdicts did not change.

| Spec action | Code site (as-built) | Invariant pinned |
|---|---|---|
| `Enter` / `IrqEnter` / `DieCheck` / `StopLeg` / `Park` (the first two legs; the park as one step) | `arch/arm64/vectors.S` `.Lel0_return`, which the `0x400` sync slot and, since #964, the `0x480` IRQ slot both branch to: `bl el0_return_die_check`, `bl el0_return_stop_check`, `bl notes_deliver_at_el0_return`; `userland_enter_held`: the die-check, `el0_birth_park`, `notes_deliver_at_el0_return` | `MeetsQueue`: the stop leg runs before the notes leg, so a note posted during a stop is met as the stop ends. `BUGGY_NOTES_FIRST` = the order before the vote (the S1 sabotage's shape). |
| `NotesLeg` (`"plain"` / `"caught"` / `"term"` / `"susp"`) | `kernel/notes.c::notes_tail_pass`, through `notes_deliver_tail` (which waits for a fork's copy and passes once more): the discard loop (`if (++*passes < NOTE_QUEUE_DEPTH) goto again; return false;`), a frame build (returns false, or true where a one-shot's row lets a stop out), a terminating default (`exits`), the stop arm ahead of them all (`notes_stop_take_locked` -> `proc_job_stop_self`, returns true, as does the orphan rule's discard) | `StopsBeforeHandler`. `BUGGY_STOP_IN_LINE` = the stop arm behind the handler's, as it was. |
| `Repass` + `Proceed` at `leg = "repass"` (the die-check, the stop leg, then `++passes`) | `kernel/notes.c::notes_tail_passes`: `while (notes_deliver_tail(ctx, &passes)) { el0_return_die_check(); el0_return_stop_check(ctx); if (++passes >= NOTE_QUEUE_DEPTH) break; }` | `NoEretUnderOwnStop`. `BUGGY_NO_REPASS` = the stop arm returns false (the S3 sabotage's shape); `BUGGY_BUDGET_FIRST` = the budget break before the die-check and the stop leg. |
| `Spend` (one budget for the passes and the discards) | `notes_tail_pass`'s `*passes` and the loop's `++passes` | `TailEnds`: a flood cannot hold the masked tail. `BUGGY_NO_BUDGET` = neither counts. |
| `Post` / `DebugStop` / `DebugResume` / `JobStop` / `JobCont` / `Kill` / `Release` | `notes_post`; `proc_debug_stop_deliver` / `proc_debug_resume`; the job stop and continue (`proc_job_stop_self`, `proc_job_cont_proc`); `proc_group_terminate`; `proc_birth_hold_release_locked` | -- |

`RunMeets` (2026-10-12, #964) is the IRQ tail's: a Thread at EL0 with a note
queued reaches the notes leg though it never enters the kernel itself, because
the tick (`IrqEnter`, weakly fair with the Thread's other steps) takes it into
the same tail. `BUGGY_IRQ_NO_NOTES` is the IRQ tail as it was, ending at the
stop leg (`seam-el0-irq-tail-no-notes`, closed).

Abstracted, said so the green reads no larger: the park (`debug_stop.tla`'s);
the masks, but for two choices they decide: ahead of a handler, whether a stop
beside a terminating note is taken or left, and behind its frame, whether the
terminating note is let in (both are possible here each time, and
`pty_stop_left.tla` has the masks); the second look of a thread whose wait had a
mask of its own, which is this loop again with a budget of its own; which thread of a Proc takes a caught note (`caught_target.tla`'s); a note
posted in the masked window between the notes leg's last decision and the eret,
which waits for the next checkpoint (a tick away at most, now that the IRQ tail
meets the queue); notes left for a self-managing Proc's
fd reader; and registers (that each pass re-reads the handler, `sp` and the
sigtab is the kernel tests' and round 1's W3). The kernel test
`rendez.tail_parks_for_the_stop_it_applies` and debug-probe's resume,
death-step and caught-step legs hold the code to the model.

Pre-commit gate: `specs/check-tail-order.sh` (the 2 clean cfgs at their pinned
counts, the 7 buggy cfgs violating their named properties), on any change to
the tails' leg order (`.Lel0_return`, either vector slot that enters it,
`userland_enter_held`), to
`notes_deliver_at_el0_return`'s loop, to what `notes_deliver_tail` returns or
spends, or to `NOTE_QUEUE_DEPTH` as the tail's budget.

## caught_target.tla — which thread takes a caught note (operator votes 2026-10-12, "Prefer running/main" and "Model it"; ARCH 8.8.3; spec-first re-enabled, model-first)

The posting walk picks one thread to take a process-directed caught note and,
in a Linux-phenotype Proc, takes the family's claim on its behalf (a
designation); only the holder may unwind for a claimed family. The model
checks that this never lets two threads hold a family and never strands a note
while a thread could take it: the designation is handed off when its thread
enters a wait that will not unwind for a caught note, released at its tail,
dropped at its exit, and every walk re-wakes a holder blocked in an unwinding
wait. The walk may pick ANY candidate in the model, so the preference order is
the tests' to pin, not this model's.

A wait that only CPUs bound (`sleep_brief`: for a fork's copy, and an unmap's for
whoever frees a piece of what it took) is no wait
to this model: its thread is in `pre`, as one that runs. So it hands nothing off,
and it stays a candidate (`fork_copy.who_waits`).

Revised while the code was written (same day, before any of it was built). The
walk's re-check reads a thread's mask and handler flag without the lock their
owner writes them under, so for a thread that is not blocked it can read a
stale value and designate a thread that has just masked the family or entered
a handler. The model now lets `Walk2` do that (`Fresh`), and such a designee
gives the designation up at its tail or hands it off as it enters a wait that
cannot unwind for it, masked or in a handler (`uentry`, knob
`BUGGY_STALE_KEEPS`). A walk owed by a release now skips the releasing thread,
whose tail has just passed the note by (`wskip`, `wcur`); without the skip a
thread whose frame cannot be built would take its own designation back at every
tick while a peer that could unwind slept on.

| cfg | knob | checks | outcome | distinct (`-workers 1 -lncheck final`) |
|---|---|---|---|---|
| `caught_target.cfg` | none; 2 threads, 2 posts, 2 waits a call | `TypeOK` + `OneClaimant` + `NoStrand` | clean | 613245 |
| `caught_target_3t.cfg` | none; 3 threads | the same | not finished (not in the gate): stopped at the host's 8 GiB disk floor on 2026-10-12 after 10 minutes on 4 workers, at depth 22 with 3397015 states queued; `TypeOK` and `OneClaimant` held over every state reached; `NoStrand`, judged only at the end under `-lncheck final`, was not judged | 12789190 reached (`-workers 4`) |
| `caught_target_buggy_double_designate.cfg` | `BUGGY_DOUBLE_DESIGNATE` | the invariants | violation (`OneClaimant`) | 371 |
| `caught_target_buggy_no_handoff.cfg` | `BUGGY_NO_HANDOFF` | the invariants + `NoStrand` | violation (`NoStrand`) | 611617 |
| `caught_target_buggy_unlocked_designate.cfg` | `BUGGY_UNLOCKED_DESIGNATE` | the same | violation (`NoStrand`) | 632863 |
| `caught_target_buggy_no_rekick.cfg` | `BUGGY_NO_REKICK` | the same | violation (`NoStrand`) | 613245 |
| `caught_target_buggy_exit_keeps.cfg` | `BUGGY_EXIT_KEEPS` | the same | violation (`NoStrand`) | 639673 |
| `caught_target_buggy_release_no_wake.cfg` | `BUGGY_RELEASE_NO_WAKE` | the same | violation (`NoStrand`) | 165597 |
| `caught_target_buggy_irq_no_notes.cfg` | `BUGGY_IRQ_NO_NOTES` | the same | violation (`NoStrand`) | 613245 |
| `caught_target_buggy_stale_keeps.cfg` | `BUGGY_STALE_KEEPS` | the same | violation (`NoStrand`) | 616829 |
| `caught_target_direct.cfg` | none; one process-directed post, one direct, a caught family | `TypeOK` + `OneClaimant` + `NoStolenDirect` + `NoStrand` + `NoDirectStrand` | clean | 795560 |
| `caught_target_direct_fatal.cfg` | none; the same, a family whose default terminates (`DIRECT_FATAL`) | the same | clean | 434763 |
| `caught_target_buggy_direct_to_queue.cfg` | `BUGGY_DIRECT_TO_QUEUE` (no process-directed post) | the invariants | violation (`NoStolenDirect`) | 57 |
| `caught_target_buggy_direct_claims.cfg` | `BUGGY_DIRECT_CLAIMS` | the invariants | violation (`OneClaimant`) | 993 |
| `caught_target_buggy_direct_needs_claim.cfg` | `BUGGY_DIRECT_NEEDS_CLAIM` | the invariants + `NoDirectStrand` | violation (`NoDirectStrand`) | 812160 |
| `caught_target_buggy_direct_no_rouse.cfg` | `BUGGY_DIRECT_NO_ROUSE` | the same | violation (`NoDirectStrand`) | 792792 |
| `caught_target_buggy_direct_no_observe.cfg` | `BUGGY_DIRECT_NO_OBSERVE` | the same | violation (`NoDirectStrand`) | 813712 |
| `caught_target_buggy_fatal_unwinds_only.cfg` | `BUGGY_FATAL_UNWINDS_ONLY`, `DIRECT_FATAL` | the same | violation (`NoDirectStrand`) | 422531 |
| `caught_target_buggy_direct_stale_mask.cfg` | `BUGGY_DIRECT_STALE_MASK` | the same | violation (`NoDirectStrand`) | 3174542 |

Each counterexample was read for its mechanism, not only its verdict: the
designee blocks in a hold wait holding the family while a peer sleeps in an
unwinding wait (`NO_HANDOFF`); the walk's pick masks the family and blocks in
an unwinding wait between the pick and the designation, and is designated
inside it (`UNLOCKED_DESIGNATE`); a claimant whose note a peer's
tail delivered carries on into an unwinding wait, a second note posts, and no
walk wakes it (`NO_REKICK`); a sleeper claims and unwinds while the walk
designates another thread (`DOUBLE_DESIGNATE`); the designee exits
(`EXIT_KEEPS`); the designee delivers one of two notes, masks the family, and
its release wakes no one (`RELEASE_NO_WAKE`); the designee spins at EL0 and its
IRQ tail has no notes leg (`IRQ_NO_NOTES`); the walk picks a thread on its way
to its tail, the thread delivers the other note and enters its handler, the
designation lands after its release, and the thread carries it into an
unwinding wait while a peer sleeps in one (`STALE_KEEPS`). The 2-thread counts
were re-pinned after the revision above (from 140075 clean).

Thread-directed notes (ARCH 7.6.4; the C4 chunk of the thread-model overhaul)
extended the model the same way: a word `dq` per thread, a post that names its
target, and a ghost `stolen` that a delivery of the named note by any other
thread sets. `NoStolenDirect` is `~stolen`, and `NoDirectStrand` says the word
never stays set while its one thread could take it. The existing cfgs keep their
counts, since `MAX_DIRECT = 0` disables the post. Each new counterexample was read
for its mechanism on the final model: a peer's tick tail takes the note the post
named (`DIRECT_TO_QUEUE`, which is what `tkill` did before this chunk); a direct
unwind takes the family while a peer holds its designation (`DIRECT_CLAIMS`); a
peer's designation keeps the target from unwinding as it enters a wait, the peer's
tail takes the queue's note and releases, and with the queue empty no walk comes
back, so the target sleeps on over its own note (`DIRECT_NEEDS_CLAIM`); the post leaves the target asleep in an unwinding
wait (`DIRECT_NO_ROUSE`); the post lands before the target enters a wait, the
entry does not read the word, and nothing wakes it (`DIRECT_NO_OBSERVE`, the I-9
shape); a fatal note leaves its target in a hold wait (`FATAL_UNWINDS_ONLY`); the
target unmasks, enters a wait with its word empty, and the post skips the rouse on
the mask it still reads (`DIRECT_STALE_MASK`).

The post rouses a masked target, because a rouse gated on the mask is the store-buffer
litmus test: the owner's plain store of `note_mask` and acquire read of the word, and
the poster's OR and read of the mask, can each see the other's old value. The model
cannot produce that order, since `Mask` and its tail's read are one step, so the
ghost `wasMasked` stands for the stale read. It is `FALSE` in every other cfg and
moves no count; in its own cfg it stays set, a stronger staleness than a store buffer
holds, so that cfg's space (3174542 states) is by far the largest. A disposition turning fatal after the post is not modelled either:
`DIRECT_FATAL` is a constant, and `proc_note_direct_rouse` is held by
`rendez.direct_note_turns_fatal_when_the_handler_goes`.

| Spec action | Code site (as-built) | Property pinned |
|---|---|---|
| `Post` | `notes_post` arming the caught bit, then the poster's `proc_caught_note_wake`, whose walk holds the Proc's `threads_lock` (every caught-note poster; a release and an exit run it too) | -- |
| `Walk1` (re-wake every holder in an unwinding wait; pick a candidate, never `wskip`) | `kernel/proc.c::proc_caught_note_walk` (`proc_caught_note_wake` is the walk with no skip): the holder pass under each thread's `wait_lock` (`note_claim` / `note_target` holding a queued, claimed family, `caught_wait == CAUGHT_WAIT_UNWINDS` -> `wakeup`), then `caught_pick`, which reads `caught_candidate` (not `THREAD_EXITING`, the family unmasked, no handler, `caught_wait != CAUGHT_WAIT_HOLDS`) without the lock | `NoStrand` (`NO_REKICK` drops the holder pass) |
| `Walk2` (re-check, designate) | `caught_designate`: the pick's `wait_lock` taken, `caught_candidate` again (`Fresh`: the wait's kind and the exit read exactly there, the mask and the handler flag exactly only for a blocked thread), then the CAS of the family's claim bit (caught set, claim clear) and `note_target`; a stale pick is re-picked with the same skip, and after `CAUGHT_REPICKS` the walk wakes every unwinding sleeper (`caught_wake_unwinders`) | `OneClaimant` (`DOUBLE_DESIGNATE` drops the open check); `NoStrand` (`UNLOCKED_DESIGNATE` drops the re-check) |
| `EnterUWait` / `EnterHWait` / `Handoff` | `kernel/sched.c::sleep_caught_wait_enter`, called by `sleep_common` / `tsleep_common` under `wait_lock` on entry: `caught_wait` published (`thread_caught_wait_kind`; a thread in a handler waits as `HOLDS`), the outer kind restored on every exit (the stop park nests a wait in a wait); a designation the wait cannot honour, every family for a hold wait and a masked one for an unwinding wait (`uentry`), dropped by `notes_handoff_target`, which walks if the note is queued, before the thread blocks | `NoStrand` (`NO_HANDOFF`; `STALE_KEEPS` keeps the `uentry` designation) |
| `Resume` (the unwind test) | the register-then-observe and post-`sched()` arms: `thread_caught_note_unwinds` -> `thread_caught_note_claim`, where a designee's `note_target` becomes its `note_claim` | `OneClaimant` |
| `Unwound` / `FlushDone` / `ContWait` | the 9P client's caught-note unwind: `Tflush`, then the flush wait, killable only (ARCH 8.8.3 *A 9P wait honours flush(5)*); the claim kept to the tail | -- (the flush's end is a fairness assumption) |
| `Irq` | `arch/arm64/vectors.S` `0x480` -> `.Lel0_return` (#964) | `NoStrand` (`IRQ_NO_NOTES`) |
| `Deliver` / `Release` | `kernel/notes.c::notes_deliver_at_el0_return`: the delivery loop, then `notes_release_claims` (the claim and the designation; a walk skipping the releaser while the note is queued) | `NoStrand` (`RELEASE_NO_WAKE`) |
| `Exit` | `kernel/proc.c::thread_exit_self` -> `notes_exit_drop_locked`: the claim and the designation dropped and the walk run under the `threads_lock` hold that commits `THREAD_EXITING` | `NoStrand` (`EXIT_KEEPS`) |
| `PostDirect` | `kernel/proc.c::proc_note_thread`, under `p->threads_lock` alone (ARCH 7.3.1 has no `threads_lock` <-> `q->lock` edge): the tid found, an atomic OR of `Thread.note_direct`, then under the target's `wait_lock` the rouse, masked or not: `caught_rouse_locked` for a caught note, any rendez but `debug_rendez` plus a kick for a fatal one | `NoStolenDirect` (`DIRECT_TO_QUEUE`); `NoDirectStrand` (`DIRECT_NO_ROUSE`, `FATAL_UNWINDS_ONLY`, `DIRECT_STALE_MASK`) |
| `DirectEnds` / `UnwindDirect` | `kernel/notes.c::thread_caught_note_claim`: an unmasked direct bit with a live handler returns true without touching `note_claim` or `note_target`; `thread_die_pending` for a fatal one, whose mask gate is the only one | `OneClaimant` (`DIRECT_CLAIMS`); `NoDirectStrand` (`DIRECT_NEEDS_CLAIM`) |
| `HoldEnds` / `ResumeHold` | `thread_die_pending` in `sleep_common` and `tsleep_common`, register-then-observe and post-`sched()`: it ends every wait but the debug stop | `NoDirectStrand` (`FATAL_UNWINDS_ONLY`) |
| The reads in `EnterUWait` / `EnterHWait` / `Handoff` | the same predicates, read under `wait_lock` on entry, the lock the post's rouse takes | `NoDirectStrand` (`DIRECT_NO_OBSERVE`) |
| `TakesDirect` / `Deliver` | `kernel/notes.c::notes_tail_candidate_locked` (a queued kill, then the lowest unmasked direct bit, then the queue's FIFO) and `notes_tail_consume_locked` (a `fetch_and`, last, that delivers nothing if a discard took the bit) | `NoStolenDirect` |
| `DeliverFatal` | the tail's `exits_note`, the group's one death | `NoDirectStrand` |

Abstracted, said so the green reads no larger: one note family; a delivered
note's handler is one bit (`inh`) that `rt_sigreturn` clears; discarded and
uncaught notes (the terminate latch's wake is `death_wake.tla`'s and §8.8.2's);
the preference order; the kick (the tick is the fairness that matters, a kick
only makes it prompt); a call enters at most `MAX_WAITS` waits. For a direct note,
also: one post, so no coalescing; `SIG_IGN` at the post and in
`notes_discard_name`'s walk; the self-managing fallback to the queue and
`notes_mark_self_managing`'s move; a native Proc's direct note, which rides its
waits out as a queued caught note does (`proc_caught_note_eintr_ready`), and is
left out of the model. The kernel
tests in `test_rendez.c` (`rendez.caught_note_prefers_awake`, `_poster_first`,
`_handoff` (sleep and tsleep), `_exit_drop`, `_holder_rewake`,
`_native_kicks_only`, `_repick_fallback` (the model's `Walk2` re-picks
without bound; the code stops at `CAUGHT_REPICKS` and wakes every unwinding
sleeper instead, which this test holds with forced stale picks), and the
rewritten `_one_unwind` and `_release_wakes_peer`), viv-pheno-probe L331-L333
(a running main takes `SIGCHLD` with a polling peer undisturbed) and jc-probe's
spinint and spinnote rungs (a native spinner ended by Ctrl-C, and one whose
handler runs) hold the code to it. `test_rendez.c`'s `rendez.direct_note_*`, `test_notes.c`'s
`notes.direct_*`, viv-pheno-probe L339-L343 and pouch-hello-threads' `kill-*` and
`raise-masked` legs hold the direct half.

Pre-commit gate: `specs/check-caught-target.sh` (the 3 clean cfgs at their pinned
counts, the 15 buggy cfgs violating their named properties), on any change to
`proc_caught_note_walk`, `thread_caught_note_claim`, `notes_release_claims`,
`sleep_caught_wait_enter`, `notes_handoff_target`, `notes_exit_drop_locked`,
`proc_note_thread`, `notes_tail_candidate_locked`, `notes_tail_consume_locked`,
`thread_die_pending`, or where a claim, a designation or a direct bit is set or
cleared.

## tapestry_present.tla — T-1 (the surface present/weave lifecycle; spec-first re-enabled, model-first)

Status: **spec landed model-first @005591ba (V3; two design-holotype rounds
refined it — the R2-F2 explicit dual refcount lifted clean TLC to 5413
distinct states); the KERNEL SHARE HALF landed at G-2** (the DMA-weave
`burrow_share_into` admission + the Weft generalization; the ABI
`SYS_DMA_CREATE_WEAVE`/`SYS_WEFT_UNSHARE` user-signed-off 2026-07-19); **the
SERVER HALF landed at G-3** (tapestryd stage 0 + the R2-F3 reaper — the map
below); **the GPU-COMPOSED path landed model-first at Warp-C C-1**
(2026-08-16, GPU-DESIGN §4.5.6 — model BEFORE impl); **its impl sites landed
at C-2c (Attach/Detach) and C-3 (ComposeBlit/ComposeComplete, 2026-08-17)**
— the binding paragraph below.
Clean cfg GREEN 5413 distinct (unperturbed across G-2 and G-3 — neither impl
half changed the model — and unperturbed across C-1, C-6 AND the W-3b
presentable extension, each re-measured as its additivity control); liveness
GREEN (`EventuallyRetired` incl. across `ServerDeath`); the 10 buggy cfgs
each fire their named invariant (`premature_reuse` → RecycleGate,
`retire_during_transfer`/`reweave_without_quiesce` → NoTornScanout,
`map_after_retire` → NoStaleMap, `drain_skipped` → NoTornCompose,
`blit_during_fill`/`fill_during_blit` → NoStaleCompose, `readback_free` →
NoTornReadback, `punbind_skipped`/`pdrain_skipped` → NoTornPresentable).
`ALLOW_ASK_AGAIN` (2026-12-25) adds `MapRefused` (kernel `weft_map_claimed`'s
refusals, all after the share is taken) and `AskAgain` (tapestryd `share_anew`);
with it off the counts above must not move; with it on over the plain clean cfg
it measures 17359, and both new actions fire (TLC coverage).
Gate: `specs/check-tapestry.sh` (7 clean + 10 buggy; the composed pair now
pinned at 94680, the presentable pair at its first-measurement counts).

### The C-1 composed extension (model-first; no impl site yet)

Behind `ALLOW_COMPOSE`, so the direct path is bit-recoverable. New actions
and the sites they will bind at C-2/C-3:

- **`Attach(g)` / `Detach(g)`** ↔ the compositor-context attach verb C-2
  builds. `ctx_attach_resource` is the I-45 AUTHORITY-CONFERRAL point, not a
  formality: P1b measured that without it vrend refuses the cross-context
  blit by name (`Illegal resource 1080`) and with it the blit runs. `Detach`
  requires `~InBlit(g)`.
- **`ComposeBlit(g)` / `ComposeComplete(g)`** ↔ the per-frame
  `VIRGL_CCMD_BLIT` list in one fenced `submit_3d`, and the fence retiring →
  `SET_SCANOUT`(screen) + `RESOURCE_FLUSH`. `ComposeBlit` requires
  `filled[g]` — the resource has been populated at least once — which is
  deliberately NOT the same as `intransfer = 0`, a condition equally true of
  "the fill landed" and "no fill was ever issued".
- **`DrainedOfBlits(g)` on `ServerRelease` + `Free`** ↔ the real drain the
  §28 I-40 row pre-recorded as owed. Modeled as an OMITTED CONJUNCT under
  `BUGGY_DRAIN_SKIPPED` rather than as a twin buggy action, so the buggy arm
  differs from the correct one in exactly the conjunct under test.

### The C-2c/C-3 binding (landed 2026-08-17; the composed actions have impl sites)

- **`Attach(g)`** ↔ `Comp::comp_import_slots` (every slot resource of a
  generation, at `alloc_weave`, WITNESSED by a slot→sentinel copy inside
  `COMPOSITOR_CTX`, C-2c) and `Comp::comp_import_bo` (the GL adoption's
  consented BO at `present-to`). The recorded fact is `Surface.comp_attached`
  / `WarpBo.comp_imported`, false = fail closed. **`Detach(g)`** ↔
  `Comp::comp_detach_res` from `release_gen`, `retire` step (4),
  `wbo_retire`, `comp_release_bo`, `comp_release_consents_for` — always
  BEFORE the resource's unref.
- **`ComposeBlit(g)` / `ComposeComplete(g)`** ↔ C-3's Composed present arm
  (`Conn::present`): TRANSFER_TO_HOST_2D of the damage into the presented
  slot's own resource, then `Comp::submit_blits(COMPOSITOR_CTX, …)` — one
  `VIRGL_CCMD_BLIT` per compose op, box-corrected by the measured
  `BlitConv` — on the compositor context's **SYNCHRONOUS slot**
  (`Gpu::submit_3d_sync`), then `RESOURCE_FLUSH`. The C-1 paragraph above
  bound these to "one fenced `submit_3d` … the fence retiring"; the landed
  form is the synchronous REFINEMENT of that: the blit's response arrives
  inside the present dispatch, so `ComposeBlit` and `ComposeComplete` close
  in one dispatch and the in-flight blit set is empty at every retire point
  — the same by-construction shape as `intransfer = 0`. `filled[g]` ↔ the
  transfer that precedes the blit in the same dispatch (a blit never names a
  slot the present did not just fill, and never a resource without
  `comp_attached`).
- **`DrainedOfBlits(g)` on `ServerRelease` + `Free`** ↔ holds by
  construction at C-3 (nothing is in flight past a response; the GL object
  lifetime rules cover the host side of an issued blit). The **fenced,
  pipelined** form — flush riding fence completion, the drain as a real wait
  — was named the C-4+ evolution; **C-4 (2026-08-17, GPU-DESIGN §4.5.12)
  measured that the sync round trips were NOT the residual** (the health
  verify's GPU drain was, and it is gone) and left the sync form in place,
  so the fenced form is unscheduled. Whoever builds it must implement the
  drain before touching retire; `drain_skipped` stays its counterexample.
  The C-4 health-verify change (a buffer pair, issued per period and read a
  period later) is below the model: the verify is a witness, not an
  ordering step, and no spec action names it.
- The **exclusion** the obligation below asked for landed at C-2d-b as ONE
  HOST RESOURCE PER SLOT (GPU-DESIGN 4.5.8): a fill of slot j and a blit of
  slot i (i≠j) touch different objects; same-slot fill-vs-blit is separated
  by the synchronous present (blit response before the CQE that recycles
  the slot) — the GL-execution residual is P2, measured 0/500 (4.5.4).

### The C-6 readback class (spec landed 2026-08-18, model-first; the impl BOUND at C-6b the same day)

Behind the same `ALLOW_COMPOSE` switch (additive by measurement: the six
direct-path cfgs reproduce **5413** distinct states exactly with the new
variable never leaving FALSE; the composed clean cfgs grow to 94680):

- **`ComposeReadbackIssue(g)`** ↔ `Comp::rb_request` → `Comp::rb_issue`
  (`usr/tapestryd/src/server.rs`), called from the composed-GL present's
  `!done` arm in `Conn::present`: a **fenced** `Gpu::transfer_from_3d_comp`
  (`gpu.rs`; the reserved slot `COMP_FSLOT`, `FenceTag { comp: true,
  readback: true, ctx_pub: <the client's> }` — the client's id, NOT 0, see
  GPU-DESIGN §4.5.13 AS-BUILT 1), the record `Comp.comp_rb` written, the
  tpresent replied immediately. Before C-6b this was a synchronous
  `transfer_from_3d_sync` inside one dispatch (the I-40 by-construction
  shape that needed no model). `~InRead(g)` on Issue ↔ ONE in flight
  compositor-wide (`comp_rb.is_some()` → `rb_enqueue`, the gen-pinned
  `rb_wanted` FIFO; latest wins at issue time). `filled[g]` ↔ the client
  presented a frame that exists (`gl_adoption` resolves). NO `attached[g]`
  (the readback runs under the CLIENT's ctx — the arm for the un-imported
  BO) and NO `FillLanded(g)` (the device serializes the read against the
  fill: the in-order controlq + the synchronous host read, verified against
  virglrenderer 1.1.0 `vrend_renderer_transfer_send_iov`).
- **`ComposeReadbackComplete(g)`** ↔ `Comp::comp_readback_retired`, reached
  from `warp_service_fences` for every `tag.comp` retire BEFORE
  `warp_pump_retires` in the same pass (the pump's decrement may have just
  quiesced a retiring BO; the compose must read `va` before that free): the
  re-validation (same surface gen, scanout still Composed, `gl_adoption`
  still resolving to the same ctx/BO/res/va/w/h — a retiring BO/ctx fails
  it) then `blit_composed_pixels(.., Some(va))` + `screen_push`; the frame
  is DROPPED (`rb_dropped`) otherwise. `comp_rb_pump` at the end of the pass
  issues the next wanted incarnation.
- **`DrainedOfReadbacks(g)` on `ServerRelease` + `Free`** ↔ the readback is
  counted in the owning ctx's `fences_in_flight` (`rb_issue` increments;
  the pump's common arm decrements on the tag) so every quiesce predicate —
  `wctx_retire`, `warp_pump_retires`, `wbo_destroy`'s leak posture — holds
  the backing the device is writing into; abandonment at
  `FENCE_ABANDON_MS` sets `fence_poisoned` on the client's ctx like a client
  fence would (the device may still write that backing) — which is exactly
  why the tag must carry the client's ctx_pub. Modeled as an OMITTED
  CONJUNCT under `BUGGY_READBACK_FREE`
  (`tapestry_present_buggy_readback_free.cfg`, `NoTornReadback` violated in
  11 states: … `ClunkMap` → `ComposeReadbackIssue` → `Destroy` →
  `ServerRelease` → `Free` with the readback still landing) — the graver
  twin of `drain_skipped`: a device WRITING freed pages, not reading them.
- **Below the model** (durations and bounds, not states): the reserved fenced
  slot (`Controlq::alloc_comp_slot`; the client pool is `0..COMP_FSLOT`),
  `WarpCtx.comp_rb_in_flight` subtracted in `warp_fenced_admit`, the
  sync-slot deadline widened to `FENCE_ABANDON_MS` in
  `Controlq::submit_and_wait` while `readback_in_flight()` (any tag with the
  `readback` bit — a client `transfer_3d(to_host = false)` or ours; sticky
  for the wait once observed) (F2b), and `Cost::ReadbackWait`. Gate:
  `warp-prove readback` / `tools/warp-host.sh readback` (ARM / DEEP / LIVE
  / DEADLINE verdict arms + the F2B measurement).

### The W-3b presentable class (spec landed 2026-08-26, model-first; the impl sites land at W-3c)

The Warp-WSI FOURTH in-flight class (`docs/WARP-WSI-DESIGN.md` §6): a venus
swapchain image as a first-class **presentable** — a never-mapped
HOST3D blob, display shape declared at registration. Behind its OWN switch,
`ALLOW_PRESENTABLE` (C-1/C-6 shared `ALLOW_COMPOSE`; this is a new object,
not a new arm of the weave), additive by measurement: with the switch off
ALL FOUR pre-existing clean cfgs reproduce exactly (5413 / 5413 / 94680 /
94680 — the composed pair is now PINNED in the gate, which the C-6 close
left unpinned); with it on, the all-features clean cfg measures 1557073
distinct states. The presentable has NO GUEST PAGES, so its invariant
protects the HOST resource's lifetime against the display's observers — the
`gl_evict_res` class, host-side UAF with cross-client blast radius on the
documented-trusted host. Action ↔ site (registration/teardown landed at W-3c-1; the bind at W-3c-2; the compose class W-3d-owed):

- **`PRegister`** ↔ `ctx/<id>/img/new` (venus alloc + registration
  collapsed: between the two the blob is an ordinary venus resource nothing
  display-side can name). **`PDestroy`** ↔ `img/<n>/ctl destroy`,
  `vkDestroySwapchainKHR`, or the owning ctx's death sweep — one teardown
  path.
- **`PPresentBind` / `PUnbind`** ↔ the Direct arm's `SET_SCANOUT_BLOB` bind
  and the binding ENDING however it ends (explicit disable, replaced by
  another source's bind, the teardown's evict step). The standing observer.
  **AS BUILT at W-3c-2**: `PPresentBind` = `Comp::direct_bind_adopted`
  (`usr/tapestryd/src/server.rs` — the one family-dispatch site, reached
  from the F16 pending switch and the steady-state defensive rebind);
  `PUnbind` = `gl_evict_res` however reached (`wimg_teardown`, surface
  teardown, retarget). The compose read class (`PComposeIssue`/`Complete`)
  is RESEQUENCED to W-3d slice 1 with the drain (the run-6 fork
  resolution): W-3c-2's Direct adoption creates no `pinflight` member, so
  `PDrained` stays vacuously discharged.
- **`PComposeIssue` / `PComposeComplete`** ↔ the Composed arm READING the
  presentable: the C-3 cross-ctx blit or the C-6 readback's SOURCE side —
  one class, because both only read it. The readback's WRITE side lands in
  the destination weave's pages and is the EXISTING `inread` class ("the
  C-6 bookkeeping carries over unchanged", WSI-DESIGN §4.3) — deliberately
  NOT re-modeled as a coupling.
- **`PClientRelease` / `PServerRelease` / `PFree`** ↔ the I-7/I-37 holder
  discipline extended by one class: venus allocation + registration + the
  two observer arms; the blob's UNREF only after ALL FOUR release. A client
  destroying its VkImage under a live scanout binding is legal and is
  exactly why the discipline is last-of-all, not client-decides.
- **`PUnbound` + `PDrained` on `PServerRelease` + `PFree`** ↔ the
  display-safe teardown ("gap 7"): unbind-BEFORE-unref + the compose drain.
  OMITTED-CONJUNCT sabotage per direction: `BUGGY_PUNBIND_SKIPPED` →
  `NoTornPresentable` (the display left scanning a destroyed resource),
  `BUGGY_PDRAIN_SKIPPED` → `NoTornPresentable` (the compose reads one).
- **`ServerDeath` is ATOMIC TOTALITY for this class** — deliberately unlike
  the weave arms: the backing and its observers are all device-side, so the
  reset that destroys the resource kills the binding and aborts the compose
  in the same stroke; no cross-window exists (the host's internal reset
  ordering is the trusted host half, GPU-DESIGN §9.2).
- **NOT modeled, on the record**: the CONTENT leg (stage 0 discharges
  render-vs-present ordering client-side — the backend fence-waits before
  the present RPC + wsi_common acquire; a violation tears the violator's
  own frame; the async evolution re-opens it WITH its own fence tag per
  §4.4's seam); N>1 swapchain images (N independent instances of this
  lifecycle; rotation is wsi_common bookkeeping; a bind of K+1 only ever
  ENDS K's binding earlier); the I-45 adoption gate (a verb-resolution
  guard with no lifetime edge — the ComposeNeedsAttach reasoning — enforced
  by the impl's owner-scan, prosecuted at the W-3c audit).

Liveness: `PresentableEventuallyRetired` (`retiring ~> gone`) — the ordered
teardown does not deadlock; terminates because a retiring presentable
admits no NEW observers and no holder re-arms.

**A design obligation C-1 surfaced for C-2/C-3, before any code:** the D1
recycle gate does not survive the composed path unchanged. tapestryd
allocates ONE 2D resource per surface (whole-weave `ATTACH_BACKING`,
per-present offset transfer — `usr/tapestryd/src/gpu.rs`), so guest-side
slots buy no host-side concurrency and a fill of ANY slot collides with a
blit. In the direct path a present's terminal CQE means the host has finished
reading; once the compositor is a SECOND reader of that one resource, the CQE
stops meaning the resource is free, and nothing in the old rule notices. The
impl must supply the exclusion — fence ordering, or a double-buffered host
resource.

The G-3 action ↔ site map (the server half; `usr/tapestryd/src/server.rs`
unless noted — a USERSPACE realization: the spec's server actions are
enforced by tapestryd's own discipline plus the kernel gates the G-2 half
already binds, so a buggy compositor can break only its own display, never
the kernel invariants):

- **`WeaveFirst` (g1; backed := TRUE, serverRef := TRUE)** ↔
  `Comp::create` (the surface ctl's `create W H`) → `Comp::alloc_weave`:
  `t_dma_create_weave` (the G-2 kernel-minted share-admissible subtype) +
  `t_dma_map` + zero + `RESOURCE_CREATE_2D` (a PER-GENERATION resource id
  from `Comp::next_res_id`, above `SCREEN_RES`) + whole-weave
  `ATTACH_BACKING`. `armed` becomes real LAZILY at the first Tweft —
  `Comp::weft_ensure` (`t_weft_share`, idempotent per generation, the
  netd precedent); the Map guard is indifferent to registration timing,
  only to the retire disarm.
- **`Reweave` (g2; the resize-ack allocation) — landed at G-6b** ↔
  `Comp::resize_ack` (the surface ctl's `resize W H <serial>`): the ack
  of a size-changing CONFIGURE offer. It is THE GENERATION FENCE —
  `alloc_weave` mints the new generation FIRST (fresh DMA + fresh
  resource id), then the surface swaps `weave`/`resource_id`/`w`/`h`, and
  ONLY THEN does `h_write` send the `Rwrite` (reply-after-alloc, the
  R2-F5 precedent); the conn stream is FIFO, so every post-ack present
  validates/blits against the new geometry. Bounded to <=2 generations
  (`old_weave.is_some()` → E_AGAIN); a stale serial → E_AGAIN, an
  unknown/mismatched echo → E_INVAL — none consume the standing offer.
  The offer itself is `Comp::emit_configure_to` (recording `offered`;
  same-size = the redraw request, different = the resize offer;
  coalesce-by-replacement). The displaced g1 drains PASSIVELY (its last
  content stays displayed, never read again — tearing-freedom holds).
- **`RetireDisplaced` + `ServerRelease(g1)` (the displaced generation
  drop)** ↔ the `Comp::present` tail: the FIRST post-fence present shows
  g2 content (a composed blit COPIES into the screen buffer, a direct arm
  targets g2's resource), so quiesce holds by construction and g1's
  server refs drop via `Comp::release_gen` (the same R2-F5 ordering —
  unshare → detach → unref → burrow_detach → close). The client's own g1
  mapping drains via its old weave-fid `ClunkMap` in
  `libtapestry::Surface::reweave` (map-new-BEFORE-clunk-old keeps the
  client mapped throughout; #847 keeps g1's pages until then). A surface
  retire with g1 still draining releases it in `Comp::retire`'s tail.
  (Below the spec's abstraction — the reweave `Init` displacement is
  modeled delivery-agnostically; this is the scheduling refinement under
  `ALLOW_REWEAVE`'s permissiveness, the sched_oncpu precedent.)
- **`Draw` (client-side)** ↔ the client's writes into its mapped weave
  slot (`libtapestry::Surface::pixels`) — invisible to the server, as the
  model's client-half separation intends.
- **`Submit` → `Complete` (intransfer 1 → 0; the CQE = the recycle
  gate)** ↔ `Conn::present`: the tpresent Twrite validates (slot + rect
  vs the geometry — the untrusted-client boundary) then
  `TRANSFER_TO_HOST_2D` + `RESOURCE_FLUSH` run SYNCHRONOUSLY inside the
  one dispatch, and the `Rwrite` reply is the client's CQE. The
  in-flight window opens and closes within one server dispatch, so the
  in-flight present set is EMPTY at every retire decision point — the
  stage-0 realization of `ServerRelease`'s `intransfer = 0` quiesce
  guard, BY CONSTRUCTION. **A pipelined controlq (G-6+) must implement a
  real drain before touching retire** — this line is the obligation.
  *(G-6c note: multi-rect presents and TPRESENT_HOLD sit BELOW this
  action's abstraction — a rect list is still one Submit→Complete, and
  HOLD defers only the sub-CQE flush granularity [the transfer/blit
  still runs inside the dispatch; the model's intransfer window is
  unchanged]. Clean TLC re-ran unperturbed at G-6c: 5413 distinct.)*
- **`Complete`'s `displayed` update** ↔ `Comp::scanout_take`: an
  ownerless scanout is taken at present-COMPLETE (the F16
  switch-at-first-frame alignment), never before a frame transferred.
- **`Destroy`** ↔ the ctl `destroy` verb, the owning conn's
  teardown/Tversion reset (`Conn::teardown` / `drop_all_fids` →
  `Comp::retire_conn`), and the R2-F4 WEDGE force-retire.
- **`ServerRelease` (the graceful serverRef drop, post-quiesce)** ↔
  `Comp::retire`'s ordered tail: (1) quiesce — empty by construction
  (above); (2) `t_weft_unshare` BEFORE any backing free — the R2-F5
  registry-removal-before-page-free that discharges the Map guard's
  `wstate` half kernel-side (a claim racing the retire finds nothing;
  on an already-claimed share the unshare is a harmless miss); (3) the
  scanout release; (4) `DETACH_BACKING` + `RESOURCE_UNREF`; (5)
  `t_burrow_detach` + `t_close` of the weave DMA (serverRef := FALSE;
  `Free` fires kernel-side when the client's `mapped` ref also drops,
  #847).
- **`ServerDeath` (serverRef drops AT ONCE; armed dies; the client
  mapping survives)** ↔ the tapestryd Proc's death (its last thread
  out, `proc_exit_last_out`): the RW-7 quiesce in the handle close
  resets its virtio devices, then `weft_share_release_owner` GCs the
  unclaimed registry entries (`armed` := FALSE), the #847 client
  mapping keeps the pages backed (`RefImpliesBacked` across the crash —
  the R2-F2 non-vacuity check), and **the R2-F3 reaper**
  (`kernel/weft.c::weft_reap_sweep` + the kproc kthread) force-reclaims
  the orphaned client mapping after `WEFT_REAP_GRACE_NS`: the
  cross-Proc unmap under the target space's lock (pinned under `g_proc_table_lock`, locked after it)
  re-checks the G-2-audit-F1 identity guard, the budget uncharges, and
  the registration pin drops so the pixel chunk frees at reclaim.
  Regressions `weft.reap_{orphan_reclaimed,live_session_untouched,
  close_unregisters}` drive the sweep deterministically.
- **`ClunkMap` under a reaped generation** ↔ the reaper NULLs
  `wb->burrow` under `g_weft_reap_lock` and `dev9p_close` unregisters
  under the same lock BEFORE reading the binding — the disarmed
  binding's clunk-unmap cannot match and its release NULL-guards (the
  reaper-vs-close serialization).

The G-2 action ↔ site map (the kernel share half):

- **`armed[g]` (a live weave registration)** ↔ a live `g_weft_shares[]` entry
  (`kernel/weft.c::weft_share_register` mints it; tapestryd registers on the
  kernel's `Tweft` and echoes the id in `Rweft`). The registration pin
  (`burrow_ref`) is the entry's liveness authority.
- **`Map(g)`'s guard `armed[g] ∧ wstate[g] ∈ {woven, live}`** ↔ THREE
  composed kernel gates at `kernel/syscall.c::weft_map_claimed`:
  (1) `weft_share_claim_offered` — the consume-once LIVE-registry lookup (a claim
  after `SYS_WEFT_UNSHARE` finds nothing → fails closed; the R2-F5
  registry-removal-before-free + claim-re-check pair); (2)
  `weft_claimed_kind` — the kernel-minted-type authority + the server
  geometry cross-check (weave ⇒ `ring_entries == 0`); (3)
  `burrow_share_into`'s admission gate (`kernel/burrow.c`) — ANON or the
  `kobj_dma->weave` kernel-minted subtype ONLY (§18.12 R2-F1), plus the
  R2-F3 `proc_shared_map_charge` client budget. The `wstate ∉ {retiring,
  gone}` half is DISCHARGED BY THE SERVER-SIDE DISCIPLINE the unshare verb
  makes possible: tapestryd runs `SYS_WEFT_UNSHARE(id)` at/before the
  RETIRING transition (registry-removal-BEFORE-page-free), so no claim can
  land on a retiring weave — `MapStale` (the `map_after_retire`
  counterexample) is exactly the pre-G-2 gap (no unregister existed; a
  stale share stayed claimable until owner death).
- **`Map(g)`'s `armed' = FALSE` (consume-once)** ↔ `weft_share_claim_from`'s slot
  clear + pin transfer (`kernel/weft.c`; the regression
  `weft.share_register_claim` replay leg).
- **`ClunkMap(g)`** ↔ `kernel/weft.c::weft_binding_clunk_unmap` (called from
  `dev9p_close`; pid-matched + the G-2-audit-F1 IDENTITY guard — unmap only
  if the VMA at the recorded VA is still THIS weave's Burrow; drops `mapped`
  + uncharges the budget) + `weft_binding_release` (drops the registration
  pin). The RING kind keeps its audited vma_drain-at-exit lifetime (the netd
  precedent). Regression `weft.weave_clunk_unmap_guard` (revert-probed).
- **`MappedImpliesBacked` / `RefImpliesBacked` (the #847-across-crash no-UAF
  check)** ↔ the dual-refcount across the KObj_DMA SECOND domain: the
  client's `mapping_count` ref keeps the Burrow, whose create-bound
  `kobj_dma` ref keeps the pixel chunk — `burrow_free_internal`'s
  type-dispatched `kobj_dma_unref` frees only at `{h:0, m:0}` (the
  regression `weft.weave_share_and_claim`'s teardown legs).

Regressions (all revert-probed 2026-07-19: the four gate weakenings →
1167/1169 FAIL on exactly `weft.share_rejects_plain_dma` +
`weft.weave_share_and_claim`; restored → 1169/1169):
`weft.share_rejects_plain_dma` (the R2-F1 structural gate, register + claim
sides), `weft.weave_share_and_claim` (mint → admit → kind → budget → the
validate_rw kind gate → the second-domain teardown),
`weft.unshare_disarm` (owner gate + removal-before-free + fail-closed late
claim), `weft.shared_map_budget_cap` (the R2-F3 budget).

## `cow.tla` -- copy-on-write address-space sharing (LINEAGE L-4, I-44)

**Model-first: this module landed BEFORE any L-4 implementation**, per the
spec-first re-enablement for this surface (LINEAGE section 6). L-4b then landed
the break arm (`dd360f46` substrate, `f30ef3a8` clone + break), so the map below
is the as-built one; it replaces the promissory note this section carried until
L-7 F1, which still promised a future map and still described a lock the
implementation deliberately does not use.

**ONE REFINEMENT, RECORDED HERE RATHER THAN ONLY IN THE CODE.** The model says
the decide runs "under the Burrow lock". The implementation uses a GLOBAL leaf
lock, `kernel/cow.c`'s `g_cow_lock`, because after a fork the two sharers hold
DIFFERENT Burrows (a fork clones the Burrow per address space -- the Plan 9
`dupseg` shape), so there is no single Burrow lock that serializes them. A
global leaf is a strictly STRONGER serialization than the model's, so every
`cow.tla` property carries over; the direction of the refinement is what makes
that true, and reversing it (a per-Burrow lock) would NOT be sound. See
`kernel/include/thylacine/cow.h` for the same argument at the declaration.

- **`DecideLocked`** -> `arch/arm64/fault.c`'s COW write-fault arm, whose decide
  is `cow_page_break_is_sole` (`kernel/cow.c`) -- ONE critical section under
  `g_cow_lock` that reads the share count and acts on it. Splitting the read
  from the act is `cow_buggy_break`: two sharers each drop, both then read zero,
  and both take the SAME page in place -> `NoAliasedWritable`.
- **The pin across the copy** (`DecideLocked`'s `pin + 1`, released in
  `BreakFinish` -- or, under `MODEL_LEAF`, in `BreakRelease`) ->
  `arch/arm64/fault.c`, the copy arm. The implementation refines the model's
  explicit pin as a RETAINED SHARE: the breaker does not drop its share until
  after the copy AND after the leaf write (`cow_release`, put after step 5's
  replace), so the count cannot reach zero while it is reading, nor while its
  own read-only leaf still translates to the original. Same property, one
  counter instead of two.
- **`BreakReplace` then `BreakRelease`** (B-1a', 2026-09-23; `MODEL_LEAF`) ->
  step 5 of `demand_page_locked`: `mmu_replace_user_pte_attr` (the copy's
  writable leaf over the read-only one, one break-before-make), THEN
  `cow_page_put(cow_release)`. Until the round-3 audit's F12 the code put the
  share BEFORE the replace -- `cow_buggy_put_before_replace` -- and the model
  could not have caught it: `BreakFinish` is the two as one step, and a
  read-only leaf had no variable. `pter[s]` (set by `ReadFault`, the read arm's
  install) is that variable now; `NoReadableFreed` / `NoCrossSpaceRead` are the
  two chains F12 named (a peer's exit frees the page under the leaf; a peer's
  break takes it in place under the leaf). The window the model still does not
  see: the leaf write itself is a TLB break-before-make; a sibling thread's
  fault inside it is answered by step 2b (`mmu_user_pte_admits`, audit F13).
- **`FreePristine`** -> the three release sites, all routed through
  `cow_page_put` so the rule stays checkable by inspection:
  `kernel/burrow.c`'s populate-unwind, `burrow_decommit`, and the ANON_LAZY free
  arm. The free decision trusts the count and carries no extra guard ON PURPOSE:
  a protocol that lets the count lie must be caught here rather than papered
  over by a check the kernel would not have.
- **Establishment (no model action -- the precondition every other action
  assumes)** -> the THREE sites that put a page into an anon slot, each calling
  `cow_page_set_sole` while the page is still private to the call:
  `kernel/burrow.c`'s `burrow_lazy_populate`, and `arch/arm64/fault.c`'s
  demand-zero install and break-copy install. `cow_require_established`
  extincts on a page reaching any count operation at zero, which is what makes a
  MISSED establish loud instead of a silent mis-count. A fourth site putting a
  page into an anon slot must call it too.
- **`VParentCheck` / `VChildRelease`** -> `kernel/proc.c`'s
  `vfork_await_release` / `vfork_child_released` (ALREADY BUILT at L-3c-2;
  modeled retroactively, the `death_wake.tla` precedent). The check and the
  park are one atomic step because they run under one lock; splitting them is
  `cow_buggy_vfork`, where a release landing in the window is lost and the
  parent parks forever. Safety still holds there -- it is a HANG -- which is
  why the witness is the `EventuallyReleased` liveness property and not an
  invariant.

Gate (2026-08-02): `cow.cfg` clean at **580 distinct states, depth 13** (3
sharers) with Safety + `EventuallyReleased`; `cow_buggy_break` ->
`NoAliasedWritable` violated; `cow_buggy_teardown` -> `NoUseAfterFree`
violated; `cow_buggy_vfork` -> temporal property violated with Safety intact.

Gate (2026-09-23, B-1a'): `specs/check-cow.sh` on the round-4 tree -- the
eight older cfgs at their pinned counts (580 / 10636 / 231 and the five buggy
cfgs by name; `MODEL_LEAF` off is additive by measurement), `cow_leaf` clean at
**2996 distinct states** (3 sharers, Safety + `LeafSafety` +
`EventuallyReleased`), `cow_buggy_put_before_replace` -> `NoReadableFreed`
violated.

### The B-1a extension (2026-09-23; ARCH 6.5 "The permission ceiling") -- the protect actions behind `ALLOW_PROTECT`

**Spec-first for this surface, on the I-44 re-enablement**: the module was
extended BEFORE the kernel code, and the extension is ADDITIVE BY MEASUREMENT.
`burrow_protect` reaches the COW model in three places, each modeled with its
own bug flag (4-6, the one-flag-per-cfg rule extended) and each mapped to one
site:

- **`ProtectDown` / `ProtectUp`** -> `kernel/burrow.c::burrow_protect_in`: the
  precheck (`vma_reprotect_precheck_in`, every refusal decided before any
  mutation), then `mmu_uninstall_user_range` over the range, then
  `vma_reprotect_range_in` (the cut, the in-place change, the merge) -- ONE
  step under `as->lock`. The model's `ptew' = FALSE` IS the uninstall;
  `cow_buggy_protect_keeps_pte` is the prot change without it
  (`NoWritablePteBeyondProt`). The pc guard (`Protectable`: never mid-break)
  is the lock: the fault arm holds the same `as->lock` across the whole
  `demand_page_locked`, so a protect and a break of one address space never
  interleave.
- **`Fault`'s `prot = rw` guard** -> `arch/arm64/fault.c::demand_page_locked`
  step 2, which enforces `vma->prot` BEFORE step 3 resolves the Burrow: a write
  under ro/none returns `FAULT_UNHANDLED_USER` (a snare death -- the model's
  `Exit`), and no break runs. `cow_buggy_fault_ignores_prot` is the arm entering
  the break first (`BreakOnlyWhenWritable`).
- **`Reinstall`** -> the same arm's resident-hit paths (ANON_LAZY non-COW,
  ANON, FILE) installing at `vma->prot` after a protect cleared the PTE; the
  COW read arm's `install_prot = vma->prot & ~WRITE` is `ptew` staying FALSE.
- **`Held(s)` / `InitShare` / `ShareIsHolderCount`** ->
  `kernel/addrspace.c::clone_one_vma`'s `clone_cursor` dedupe: ONE
  `burrow_clone_empty` per SOURCE Burrow per fork, every later piece of the same
  Burrow mapping that clone. `cow_buggy_clone_per_piece` (`Pieces = 2`) is the
  pre-B-1a clone-per-VMA shape, and it is violated by the INITIAL state -- the
  fork itself is where that bug lives. Runtime twin:
  `cow.clone_dedupes_split_pieces`.

The ceiling itself (`prot <= prot_max`, X never a target) is a pure per-call
comparison with no interleaving and is deliberately NOT in the model; its
witnesses are `protect.ceiling_bounds_raise`, `protect.seal_lowers_ceiling`
and `protect.x_refused_before_lookup`.

Gate (2026-09-23, `specs/check-cow.sh`): with `ALLOW_PROTECT = FALSE` (and the
three new flags FALSE, `Pieces = 1`) the four pre-existing cfgs reproduce
EXACTLY -- `cow` **580** distinct states, `cow_buggy_break` NoAliasedWritable,
`cow_buggy_teardown` NoUseAfterFree, `cow_buggy_vfork` **231** states with
EventuallyReleased violated -- which is the additivity claim as a check rather
than an assertion. `cow_protect` (3 sharers, ALLOW_PROTECT, `SpecProtect` =
`Spec` + weak fairness on the vfork sub-machine, because the protect ladder
makes the state graph cyclic and WF(Next) alone would admit a protect-forever
run as a spurious liveness counterexample) is clean at **10636 distinct
states** with Safety + ProtectSafety + EventuallyReleased; the three buggy cfgs
each violate exactly the invariant they name.

Runtime regressions (`kernel/test/test_protect.c`):
`protect.pte_uninstalled_then_reinstalled_at_prot` (bug 4);
`protect.reserve_mints_exactly` + `protect.cow_split_then_break` (bug 5: a
write at none is refused, no break runs, the share count is untouched);
`cow.clone_dedupes_split_pieces` (bug 6).


## `territory_shed.tla` -- the mount-table shed at pivot / chroot (#80, ARCH 9.6.10)

**Spec-first for this surface** (operator decision 2026-09-21: "design the real
fix first"). The module was REWRITTEN after audit round 1: its first version
stated the soundness invariant against the same closure `Keep` was built from,
so it held for ANY reachability rule (the auditor's two sabotages -- `{root}`
and "every tree" -- both passed), and the union-root defect (F1) hid exactly
where the module had no walk. The ground truth is now an operational WALKER
that shares no operator with the rule.

- **`Pivot(new, upt)`** -> `territory_pivot_root` / `territory_chroot`
  (`kernel/territory.c`): the root swap and `territory_shed_unreachable_locked`
  under ONE `ns_lock` hold. `upt` is `source->union_snap->point` (an `O_PATH`
  open of a union directory; `NoPoint` otherwise). `new = root` is explored on
  purpose: the kernel skips only a swap to the SAME Spoor, and a chroot into
  another directory of the same tree is a real swap.
- **`ImplReach` / `Seeds` / `Widen` / `Close`** -> the closure pass in
  `territory_shed_unreachable_locked`: `shed_reach` of the root and of the union
  point (`Seeds`), `shed_reach`'s `any_devno` arm (`Widen`; set from
  `Dev.devno_per_walker`), and the worklist loop that runs `shed_reach` on the
  source of every member of each point it queued (`Close`). A point reached is
  marked with the pass (`mvisit_next`) and queued on its own `work` link.
- **`Keep`** -> the unlink pass over the table list (survivors keep their relative order; that
  order is the union search order, which this module does not model --
  `territory.tla`'s `OrderCorrect` owns it).
- **The walker (`WalkStart` / `WalkCross` / `WalkRestamp`)** -> `stalk_core`
  (`kernel/stalk.c`): the base (`territory_root_ref`), the union-base route
  (`union_base = base->union_snap->point`, and the zero-component `zbase` --
  the resolver's TWO consults of the point, each a seed obligation and each
  commented as one), `stalk_cross_mounts` ->
  `mount_lookup`, and `devenv_walk`'s per-caller devno stamp. The walker has NO
  upward step because the resolver has none (`..` pops the in-call trail);
  `WalkDotDot` exists only under `BUGGY_RESOLVER_DOTDOT_ESCAPES`, the
  executable form of that premise.
- **Not modelled**: refcounts (each dropped entry releases what `unmount`
  releases -- kernel tests + the audit), the fd-relative walk from a pre-swap
  directory fd (the accepted observable change, ARCH 9.6.10), `qid.path` (the
  rule is per instance and ignores it), and the DISSOLVED UNION (audit r2 F1:
  a union handle held outside the root, whose point hosts no member any more --
  the walker here starts only at the root; the rule lives in ARCH 9.6.10 and
  `stalk_core`, witnessed by `usr/symlink-probe`).
- **What TLC cannot see** (audit r2 F2): a seed missing from BOTH `Seeds` and
  `TrueStart`. With `TrueStart(r, upt) == {r}` the `buggy_no_union_seed` cfg
  reports "No error" -- rule and truth forgot the point together. The guard is
  prose: AUDIT-TRIGGERS "Mount-table SHED" item (11) and the WHY comments at
  the two `stalk.c` consults.

Gate (2026-09-21, after audit round 1): `territory_shed.cfg` clean at
**744,864 distinct states** and `territory_shed_perwalker.cfg` at **793,408**
(3 trees x 3 points; about 2 min each on 2 workers); `buggy_nontransitive`,
`buggy_no_union_seed`, `buggy_undeclared_per_walker`, `buggy_dotdot_escapes` ->
`ShedLosesNothing` violated; `buggy_keeps_all` -> `NoResidueAfterPivot`
violated. Three sabotages of the closure in scratch copies (rule too small,
rule = every tree, truth too small) each fail -- the property round 1's module
lacked. `specs/check-territory-shed.sh` runs all seven cfgs, pins the two
clean state counts, and asserts WHICH invariant each buggy cfg violates.
Re-run 2026-09-25 for B-1d-u (the shed spec itself unchanged), on thyla-keep:
both clean counts reproduced (744,864 at depth 13, 793,408 at depth 14) and
the five buggy verdicts as pinned.

## `capacity.tla` -- the I-32 page-accounting conservation law (B-1a', 2026-09-23)

**Model-first, in the same chunk as the code it constrains.** The module landed
in B-1a''s first WIP commit, before `vma_detach_range_in` existed, and the
range detach core was then written to it: the release BEFORE the geometry
change, and the D-3b replace as detach-then-insert. The trigger was two
occurrences of one shape -- the pre-B-1a piece-detach bug and the B-1a audit's
F5 (an over-charge after a MAP_FIXED window inside a touched lazy mapping) were
both a path that unmapped a slot without releasing it, in a system whose free
is Proc-agnostic. The model says why that is fatal rather than merely untidy:
`burrow_free_internal` frees a resident page but has no Proc to refund, so a
slot that loses its mapping while resident is charged for the address space's
life. `ChargeConserved` (page_count == the resident count) is blind to it --
the orphan is resident AND charged -- which is why `NoOrphan` exists as a
second invariant and why both buggy cfgs are judged on it.

- **`Touch(b, s)`** -> `arch/arm64/fault.c`, the ANON_LAZY miss: the data page
  is charged first (`proc_page_charge(p, 1)`), then `pagemap_install(&v->pm,
  .., p->as, ..)` charges the node pages it allocates to the SAME address space
  (a refused charge installs nothing and takes the graceful per-Proc
  terminate). Metadata rides the slot it indexes -- not modelled separately.
- **`Decommit(b, s)`** -> `kernel/burrow.c::release_in_pieces`
  (`SYS_BURROW_DECOMMIT` 84): take, free, uncharge per slot; the mapping kept.
- **`Detach(b, s)`** -> `kernel/vma.c::vma_detach_range_in`, phase 3:
  `burrow_release_lazy_range_in(as, v, lo, hi)` over the overlap BEFORE the
  head/tail trim, the middle split or the whole removal. The release walks
  the pagemap by PRESENT nodes (`pagemap_take_next`), puts each page
  (`cow_page_put`) and uncharges the data pages plus the nodes each take
  emptied. The mapping's own free is `vma_free_settled_deferred` with a NULL
  `settle_as` (a lazy mapping settles no record; `vma_free_deferred` is that
  no-payer form of it; AS-R9) -> `burrow_free_deferred` ->
  `burrow_free_internal`, after `as->lock` drops.
- **`Replace(s)`** -> `kernel/vma.c::vma_replace_range_in` = allocate the new
  piece, `vma_detach_range_in(.., extra_vmas = 1, ..)` the window (which
  releases the window's slots of the OLD Burrow), insert. F5 closed by
  construction: there is no second copy of the release to forget.
- **`Unmap(a)`, `ReplaceLeft(a)`** (2026-12-25, the long unmap) ->
  `kernel/vma.c::detach_in` without `at_once`, from `vma_unmap_in` and
  `vma_replace_gone_in`: past the first 256 pages a mapping goes onto
  `vma_gone.leaving` with its pages, its charge and its hold on the Burrow.
  The one hold that decides the refusals also takes the range.
- **`ReleaseLeft(m)`** -> `kernel/vma.c::vma_leaving_piece_in`, called by
  `kernel/burrow.c::burrow_gone_end` before the call returns, and by
  `ready_in` before a fork copies and before another long unmap takes its
  range. (The model frees a Burrow in the step that lets it go. In the code whoever takes the
  piece frees it after the unlock, and the unmap's call waits for that: `struct vma_help`,
  2026-12-26.) The model's guard on
  `Extend`, nothing of the Burrow leaving, is `burrow_lazy_extend`'s
  `maps != maps_here`: a mapping that is leaving counts in `mapping_count`
  and not in the list. Witnesses: `long_loops.mapped_where_it_leaves`,
  `.beside_what_leaves` (the fork), `.detach_pieces`, `.map_over_in_one_step`.
- **`CommitPay(R)`** (2026-12-26, `SYS_BURROW_COMMIT`) -> `kernel/burrow.c::stock_whole`: the count of what the
  range lacks (`lack_in`), then `stock_more`, which looks whether the space, the account and the pool have room, charges
  each once and fetches the pages. `held` is `struct user_stock`. The kernel counts with the lock free between two pieces of 256
  pages, so its count may be stale; `CommitMore` covers that.
- **`CommitPut(a)`** -> `put_piece_in`: `userland_put_in` per page, 256 in one hold of `as->lock`. The model puts one in at a
  time, which allows more than the kernel does.
- **`CommitMore`** -> the second count in the loop of `commit` (kernel/burrow.c, behind `burrow_commit`) and the `stock_more` after it. It also covers
  a fork that copied the space while the lock was free, which this model has not: the pages are copies then.
  The commit takes the lock as `fork_copy.tla`'s `Change` does (`addrspace_lock_change`), at its beginning, after each
  payment and after each piece.
- **`CommitEnd`** -> `stock_back`. Its `refused` arm is a `stock_more` that fails in the middle: what is in stays.
- **`Write(a)`** -> a store of the program's; it is in the model for `NoLostWrite` alone.
- **`FreeIfLast`** -> `burrow_free_internal` (`pagemap_destroy` with the COW
  put): Proc-agnostic, refunds nothing. The load-bearing fact.
- **The address space's death** (not modelled: one address space that never
  dies) -> `kernel/addrspace.c::addrspace_unref`: `vma_drain_in` frees
  Proc-agnostically and `page_count` dies with the space; the pool is PHYSICAL
  (`mm/phys.c`, the round-1 close), so every page the drain frees returns its
  charge at `free_pages` and nothing is left to settle. (The first fix -- a
  death return of the leftover count, found by the test that names it,
  `capacity.death_returns_charges_to_pool`: before the pool existed a charge
  that died with its counter cost nothing; with a machine-wide bound above it,
  every death leaked its RSS forever -- was superseded by the physical pool: a
  holder count returned at death would double-return what the frees return.)
- **`ChargeConserved`** -> `detach.range_trims_left_right_middle`,
  `detach.four_gib_reservation_round_trips` (8 pages + 13 nodes charged, 4 + 6
  back at the middle detach, 0 at the end),
  `capacity.pagemap_nodes_charged_and_reclaimed` (root included).
- **`NoOrphan`** -> `capacity.replace_window_releases_orphans` (the Replace)
  and `detach.range_across_burrows_and_holes` (a held Burrow ref sees the
  whole mapping ALIVE with nothing resident: the release ran before the
  mapping went).
- **`Extend(a, b)`** (ARCH 6.5's merge, B-3e vote 2, 2026-10-19) ->
  `kernel/vma.c::vma_extend_anon_in`, reached under `as->lock` from
  `kernel/syscall.c::lazy_reserve_core` (`SYS_BURROW_RESERVE` 124, the
  phenotype's anonymous mmap, `SYS_BURROW_ATTACH_LAZY` 83): the placed range
  is served by the adjacent mapping's Burrow at the offsets its bias names
  (`prev->burrow_offset` + the predecessor's length going forward,
  `next->burrow_offset - length` going backward), through
  `kernel/burrow.c::burrow_lazy_extend`, which refuses a Burrow a handle names
  and grows the pagemap (`pagemap_grow`) when the range runs past `page_count`.
  The model's guard `~resident[b][s]` is the kernel's pre-extension check
  (`pagemap_next_resident` over the slots that exist), an extinction there
  rather than a precondition.
- **`NoAlias`** -> the one-bias rule that makes the model's `s = a` true in
  the kernel: `kernel/burrow.c::burrow_lazy_bind_va0`, called from
  `vma_insert_in` once a mapping of an ANON_LAZY Burrow is linked, stamps
  `lazy_va0` at the first and marks the Burrow `lazy_multi_bias` at a second;
  `burrow_lazy_extend` refuses a marked Burrow, so the model's `s = a` holds
  for every Burrow an extension touches. The model has one address space;
  the kernel makes that true of every Burrow it extends by refusing one a
  handle names or one whose `mapping_count` exceeds its mappings in this space
  (`kernel/vma.c::mappings_here`). Witnesses:
  `anon_merge.hole_refill_joins_the_pieces` (a detach's pieces and the refill
  between them, one bias), `anon_merge.fork_clones_the_merged_burrow` (a clone
  maps at the same bias), `anon_merge.second_bias_is_never_extended` and
  `anon_merge.another_space_is_never_extended`.
- **`ZeroRead`** -> the same empty check, "a slot no mapping covers still
  holds a page (NoOrphan broken)", which needs `NoOrphan` on EVERY unmap path:
  `kernel/burrow.c::burrow_unmap_dead_in` releases a plain ANON_LAZY
  mapping's slots before the remove, as the range detach does (OPEN-BUGS
  20:36Z). Witness: `anon_merge.unmap_releases_lazy_slots`.

What the model cannot see, listed so the green reads no larger: one address
space, so no fork clone of the pagemap (`pagemap_share_leaf` is `cow.tla`'s
territory); the pool as a second bound above `page_count`, PHYSICAL since the round-1
close -- charged at `alloc_user_pages`, returned at `free_pages`, a mirror of
no counter (`capacity.pool_refuses_users_keeps_tcb`: refused at exactly K
pages, nodes and tables counted, the TCB not;
`capacity.memory_bomb_leaves_the_reserve`: the round-1 attack refused within
one touch of the room, everything returned by the decommit); the hardware page
tables, charged to the space and reclaimed as they empty (the model's slots
have no tables; `capacity.page_tables_charged_and_reclaimed`); the Image
cache's pages, charged to each space that maps them per leaf and reclaimed
from idle images under pressure (the model has no cache; the round-2 audit's
F8: `demand_page.file_pages_charge_the_holder`,
`demand_page.idle_image_reclaimed_under_pressure`); the walk bound (`pagemap_walk_steps`;
`capacity.window_sized_reservation_releases_in_bounded_steps`: the whole
64 TiB window reserved, two pages touched, released in a few thousand entry
visits, not 2^34). The merge's growth and its handle refusal are below the
model too: its Burrows have a fixed number of slots and no handles
(`pagemap.grow_keeps_every_page`, `anon_merge.growth_crosses_every_shape`,
`anon_merge.never_across_a_boundary`); so is ADJACENCY, since an `Extend`
may reuse any live Burrow, a superset of the kernel's neighbour.

Gate: `specs/check-capacity.sh`. `capacity.cfg` clean, pinned at
**121841 distinct and 1219489 generated states** (4 addresses x 2 Burrows; the
generated count is the pin that sees an action change that adds no state);
`capacity_buggy_replace_orphans.cfg` and `capacity_buggy_detach_no_refund.cfg`
must each violate `NoOrphan` with `ChargeConserved` listed ahead of it and
HOLDING -- a run that reported the counter instead would mean the model no
longer says the counter is blind; `capacity_buggy_extend_alias.cfg` must
violate `NoAlias` with `ChargeConserved`, `NoOrphan` and `ZeroRead` ahead of
it and holding, and so must `capacity_buggy_extend_over_leaving.cfg`.

## `fork_copy.tla` -- a fork's copy of the address space, in pieces (ARCH 6.5, I-44, 2026-12-26)

**Model-first, and the code follows it.** `cow.tla` begins where a fork has
ended, with every leaf read-only; this module is the fork itself, whose copy
lets the space's lock go between two pieces.

- **`Begin`** -- `kernel/addrspace.c::copy_begin`: the hold that sets
  `AddrSpace.copying`. Not while another copy runs (it is this fork's turn,
  `fork_turns.tla`), nor while something is leaving (`burrow_leaving_finish`), nor
  while `copy_holds` counts a thread between `ExitSays` and its store, or one that
  has waited and not had the lock. Then the fork looks again at the next tick, by
  itself, so there is no wake here to lose. The code begins later still, when the
  space has rested after a page fault that waited (`copy_rest_until`). That is time,
  and the module has none: it only ever puts `Begin` off, and it ends, so what is
  shown here holds with it. What it is for, that the access itself is made, `Pass`
  does not say; `fork_copy.a_store_among_forks` does.
- **`Piece`** -- `kernel/burrow.c::burrow_clone_some`, from `clone_lazy`: in one
  hold the leaves of the piece go and its pages are shared.
- **`Finish`**, **`Fail`** -- the last walk of `addrspace_clone`, which flags
  the parent only for a child that lives, then `copy_end`: the mark goes and
  every waiter is woken.
- **`Wait`** -- `addrspace_await_copy`, for a page fault
  (`arch/arm64/fault.c::demand_page_one`) and through `addrspace_lock_change`
  for a call that changes the mappings: it looks and registers in one hold, then
  sleeps. **`Pass`**: it holds copies off while it waits (`copy_holds`), so the next
  begins only when it has had the lock. **`Park`**: a stop ends that wait
  (`stop_unwinds`), and the thread parks (`proc_stop_sleeper_park`) holding
  nothing off. **`Resume`**: it takes the lock and looks again.
  `Die`: a thread that is to die does not wait, but in
  `addrspace_lock_to_finish`, where no death reaches it. `addrspace_check_change`
  stops the kernel at a change that did not ask.
- **`ExitSays`**, **`ExitStore`** -- `kernel/proc.c::thread_exit_self`:
  `addrspace_hold_copies` while the thread may sleep, then
  `thread_clear_child_tid_handoff` when it may not, then `addrspace_let_copies`.
  The frame of a note is another such stretch (`kernel/notes.c::notes_frame_begin`).
- **`Store`** -- a store through a leaf that is still writable. The hardware
  does it, and nothing stops it.

## `fork_turns.tla` -- which of several forks copies the space next (ARCH 6.5, I-8, I-9, 2026-12-26)

All of it is in `kernel/addrspace.c`, under the space's lock.

- **`Ask`** -- `turn_join`, at the top of `copy_begin`.
- **`Turned`**, **`Falls`** -- `turn_sleep`: `called` goes in the hold that looked, and
  `tsleep` asks it once more (`turn_called`) under the rendezvous' lock. With no
  deadline for one that is not the first; to the next tick for the first beside a
  hold or a rest, whose **`Tick`** is `timer_base_expire`.
- **`Begin`** -- the end of `copy_begin`; the turn stays in the ring.
- **`End`** -- `copy_end`. **`Leave`**, in every action that uses it -- `turn_leave`:
  out of the ring, and the next one called in the same hold.
- **`Refused`**, **`Die`** -- the end of `copy_begin` that answers false.
- **`Stop`**, **`Resume`** -- `turn_sleep`'s `stopped`: the turn goes back, the thread
  parks (`proc_stop_sleeper_park`), and joins again behind the others.
- **`Hold`**, **`LetGo`** -- `copy_holds` and `copy_rest_until`.

## `payer.tla` -- the payer record: pages that outlive the mapping that faulted them (vote 119, 2026-11-14)

**Model-first, written before the code it constrains**, under two
re-enablements at once: this is a share across fork (I-44, the LINEAGE surface,
`cow.tla`'s) and a page-accounting law (I-32, `capacity.tla`'s). `capacity.tla`
cannot carry it, because a record-paid Burrow breaks both of that model's
premises on purpose: several address spaces map it, its pages stay resident
when a mapping goes, and its free CAN refund (the record names who pays). The
same record has carried a private image's pages since vote 118, which no model
covered; this one covers both classes.

The binding below names the code as built (the record's rename off its
`file_` prefix a718ffba8; the shared arm 4683127c2), each row confirmed
against that tree. The vault note is spec-payer.

- **`Fork(p, c)`** -> `kernel/addrspace.c::clone_one_vma`, the
  `BURROW_TYPE_ANON_SHARED` arm (and the FILE arm, for a private image): the
  child's VMA names the parent's Burrow (`vma_alloc` takes the mapping ref)
  with `flags = src->flags & VMA_FLAG_MAX_MASK` -- no `VMA_FLAG_COW` -- and a
  stake of the child's own (`vma_alloc_clone`): no `pays`, no leaf. The model's
  `flagged[sp]` is that stake's `pays`. Nothing is charged. `vma_is_cow` is false for it, so the
  parent's leaves stay writable.
- **`Charge(sp, s)`** -> `arch/arm64/fault.c`, the shared arm's miss (and
  `file_install_locked` / `file_cluster_install_slot` for an image):
  `burrow_mint_charge(v, p->as, exempt, 1)` under `g_payer_lock` --
  `mint_payer_locked` picks the payer, a lapsed record makes the faulter the
  payer at `owed = payer_charge_pages`, `paid_link_locked` links it -- then
  `payer_adopt_if_due` (`vma_payer_adopt_in`: the leaves the space's stake
  counts refunded, and left where they are, `pays` set) before anything can bail. The
  model's `Charge` adopts atomically with every charge; the image cluster
  charges its read-ahead slot by slot after the faulting slot, so it adopts
  again after the read-ahead (audit round 35 F2: a read-ahead charge can make
  the hand-over, and the model, adopting at every charge, could not show the
  missing second adopt). The nodes (the shared arm's, vote 121; a private
  image's, vote 124) are charged the same way, inside the install (next row),
  so the shared arm adopts again after the install and the image's single
  fill adopts once, after it (audit round 38 F3: the adoption it also made
  between the two charges was redundant); the cluster's faulting slot is
  followed by its first adopt, and its read-ahead slots lack no node.
- **`Install(sp)`** -> `burrow_record_install(v, p->as, slot, newpg, ..)` in
  the shared arm and in both image fills (`pagemap_install_paid` with the
  record as the node payer; a cached image, which has no record, passes
  `pagemap_install(.., NULL, ..)`): rc 0 the page is the
  Burrow's; rc 1 a peer won (in ANOTHER address space, possibly), so the loser
  frees its page and `burrow_mint_refund(v, 1)` refunds whoever pays NOW (the
  image fills' loser arms: `demand_page.file_private_single_fill_loser_refunds`,
  `..._cluster_loser_refunds`, audit round 38 F2). Then
  the leaf, at step 5: charged iff the space does not pay (`vma_leaf_charge_in`).
  A node the slot's path lacks is one more
  `Charge` -- `record_node_charge`, all the path's nodes or none, through
  `mint_payer_locked` like a page, so it can make the hand-over -- and a node
  a racer made unnecessary is a loser's refund (`record_node_uncharge`); a
  linked node is resident until the free and no space maps it, which is the
  model's slot minted and then unmapped, so the record laws cover nodes with
  no second unit kind.
- **`Hit(sp, s)`** -> the shared arm's resident hit: `payer_adopt_if_due`, then
  the leaf on the same rule.
- **`Uninstall(sp, s)`** -> `kernel/vma.c::vma_uninstall_one_in`, the
  per-leaf refund in a space that does not pay for the Burrow
  (`vma_leaves_refund_in`; reached from the phenotype's `MADV_DONTNEED` over a
  shared range, and the protect and unmap paths).
- **`Unmap(sp, s)`** -> `vma_detach_range_in`: the uninstall (above), then NO
  release -- `lazy_release_admits` admits `ANON_LAZY` alone -- then the
  geometry. The whole mapping's drop is `vma_free_settled_deferred`; the last
  one anywhere reaches `burrow_free_internal`.
- **`FreeOrKeep`** -> `burrow_free_internal`'s `ANON_SHARED` arm (and FILE's,
  for a private image): `burrow_payer_release` refunds `payer_charge_pages` to
  the payer if the record has one and unlinks it, then `pagemap_destroy`.
- **`Die(sp)`** -> `kernel/addrspace.c::addrspace_destroy`: `vma_drain_in`,
  then `burrow_payers_lapse(as)` (every record on `as->paid_burrows` unlinked,
  its count kept), then `addrspace_lifetime_put`.
- **`RecordIsResidency` / `ChargeExact`** -> the kernel tests
  `shared_anon.*` (the creator charged per mint by any sharer; a child's leaf
  charged and its own pages free; the loser's refund; the hand-over at the
  creator's death charging the residency; the adopt) and the vote 118
  `demand_page.file_private_*` set for the image class.
- **`NoFreedLeaf`** -> `shared_anon.unmap_keeps_the_page` (the payer unmaps
  every mapping it has, and the child's leaf still names the page, its
  contents intact) and `shared_anon.dontneed_keeps_contents` (a DONTNEED
  uninstalls and releases nothing).
- **`PayerIsLive` / `DeadUntouched`** -> the lapse in `addrspace_destroy`,
  witnessed by the host fixture `tools/host-tests/addrspace-lifetime.c` (the
  lapse after the drain, before the last lifetime drop) and
  `shared_anon.creator_death_hands_over`.
- **`LapseOnlyAtDeath`** -> there is no settle on an unmap for a record-paid
  Burrow: `settle_as` in `vma_detach_range_in` is non-NULL only for eager
  `BURROW_TYPE_ANON` (#131's rule is that type's alone).

What the model cannot see, said so the green reads no larger: one Burrow; no
cap, exemption or pool -- they bound how much is charged, never to whom (the
shared arm's nodes ARE charged to whom the record says, vote 121, and so are
a private image's, vote 124, as the `Install` row maps them); the
descriptor's lifetime (the host fixture's); and no geometry below "which slots
a space maps", so the one stake of a cut mapping's pieces, the protect paths and
the fixed overlay are the kernel tests'. A space's own steps are atomic in the
model because its `as->lock` serializes them; only the mint is split, at the
two locks it takes in turn.

Gate: `specs/check-payer.sh`. `payer.cfg` clean (three spaces, two slots),
15827 distinct and 90131 generated states (TLC, 2026-12-26, and an explorer written apart;
15603 and 89443 while the
adoption took the leaves out, until 2026-12-25); the seven buggy cfgs each violate their named
invariant -- three of them with a law that must HOLD listed ahead
(`loser_keeps_charge`: ChargeExact; `unmap_releases`: RecordIsResidency and
ChargeExact; `unmap_lapses`: ChargeExact).

---

## Spec-first re-enablement record (moved verbatim from CLAUDE.md, 2026-08-05)

The six standalone re-enablement paragraphs below lived in `CLAUDE.md`'s
spec-first section; they moved here verbatim when CLAUDE.md was slimmed.
Later re-enablements (cons_poll, net_poll, fs_cache, sched_tickless,
pty_stop, reader_frame, ...) are recorded per-row in
`docs/AUDIT-TRIGGERS.md`.

**RE-ENABLED for the SMP scheduler/thread-lifecycle (user-directed, 2026-06-05; deep-smp-review).** This is re-enabling point (a) realized: the deep SMP review found the original `specs/scheduler.tla` was structurally blind to the bug class (it models `Steal` atomically with no `on_cpu`), which is why the on_cpu protocol + boot-CPU idle dispatch accreted point-patches (#788/#806/#860). The SMP redesign (ARCH §8.4) is **model-first**: `specs/sched_oncpu.tla` (the diagnostic — reproduces #860) + `specs/sched_alpha.tla` (the gating model for the target design — TLC-green) are written + checked BEFORE the impl, and every redesign sub-chunk is validated against `sched_alpha.tla`. The HMP placement *logic* is additionally logic-verified by a synthetic-asymmetric-DTB unit test; the empirical EAS tuning is deferred to real heterogeneous hardware (ARCH §8.4.4). Re-enabled for THIS surface only; the broader suspension stands elsewhere.

**RE-ENABLED for the ASID generation-rollover (user-directed, 2026-06-10; HOLOTYPE RW-1 B-F1).** The second instance of re-enabling point (a): the rolling-ASID redesign (ARCH §6.2.1) replaces the per-Proc-permanent-ASID model — which extincted the kernel on the 256th concurrent Proc (an unprivileged whole-system DoS) — with the Linux arm64 rolling-ASID cache (generation counter + per-CPU active/reserved + TLB-flush-on-rollover). Its central hazard, a generation rollover concurrent with another CPU's context switch reassigning a live ASID (→ two address spaces alias one ASID → wrong TLB translation → silent cross-Proc corruption), is the famous, subtle rolling-ASID SMP race — exactly the class that benefits from machine-checked exploration. **Model-first**: `specs/asid.tla` (clean + the `rollover_steals_active` buggy cfg) is written + TLC-green BEFORE the impl; the impl is validated against it. Re-enabled for THIS surface only; the broader suspension stands elsewhere.

**RE-ENABLED for the death-wake cascade (user-directed, 2026-06-10; HOLOTYPE RW-2 SA-1).** The third instance of re-enabling point (a), and the first applied *retroactively* to an already-shipped, audit-clean mechanism rather than ahead of an impl. The RW-2 holotype review confirmed the #809/#811/LS-5 group-terminate death-wake cascade SOUND under composition, but surfaced that the **single most bug-prone lineage in the tree** (#788/#806/#807/#808/#860/#809/#811/#926 — eight bugs) carries **no machine-checked model**: `specs/sched_alpha.tla` proves migration safety but models a wake only via the benign `Place`; nothing modeled `group_exit_msg` / the per-Thread `wait_lock` register-then-observe / the cascade walk. This is exactly the deep-smp-review situation (the original `scheduler.tla` was "structurally blind to the bug class") — the user voted to model it. **`specs/death_wake.tla`** (clean cfg TLC-green: safety = no-lost-death-wake [I-9 generalized] + exactly-once-ZOMBIE / no-EL0-after-ZOMBIE [I-24], plus the `EventuallyReaps` liveness witness that the hang cannot occur; + `death_wake_buggy.cfg` = `BUGGY_OBSERVE_BEFORE_REGISTER`, the executable counterexample of the #809-audit F1 lost-wake / non-reaping hang that register-then-observe closes) is the model. It pins the existing impl (`kernel/sched.c::sleep`/`tsleep`, `kernel/proc.c::proc_group_terminate`); the SPEC-TO-CODE map records the action↔site mapping, and the buggy cfg is a pre-commit gate for any future change to the wait_lock / rendez / cascade protocol. Re-enabled for THIS surface only; the broader suspension stands elsewhere.

**RE-ENABLED for the hardware allowance (user-directed, 2026-06-15; Menagerie build-arc, I-34).** The fourth instance of re-enabling point (a). The Menagerie driver framework (`docs/MENAGERIE.md` §4) scopes the coarse `CAP_HW_CREATE` per-Proc to a bounded *allowance* (the I-25-scope analog for hardware), checked at the three `SYS_MMIO/IRQ/DMA_CREATE` gates (`kernel/syscall.c:216/368/458`). Its central hazard is the famous scope-revocation SMP race: a `SYS_*_CREATE` reading + acting on a Proc's allowance concurrent with a `DeviceRemoved` revoking it — an in-flight create must not slip a handle through a being-revoked allowance (the I-25-teardown × I-30-submit-pin class — exactly the kind that benefits from machine-checked exploration). **Model-first**: `specs/allowance.tla` (extending the I-25 scope model; clean cfg TLC-green + a buggy cfg for the revoke-vs-create race, the executable counterexample) is written + TLC-green BEFORE the impl; the impl (the per-Proc allowance set + the three create-gate checks + the revoke path) is validated against it. Re-enabled for THIS surface only; the broader suspension stands elsewhere.

**RE-ENABLED for the capability network dataplane (user-directed, 2026-06-20; NET-THROUGHPUT / the Weft arc, I-37).** The fifth instance of re-enabling point (a). The Weft dataplane (`docs/NET-THROUGHPUT.md`) gives a confined Proc a per-flow, capability-scoped, zero-copy shared-page path to its `/net` flows — netd does the control-plane setup at grant, the bytes then flow through a shared Burrow with **no per-op mediation** (the Snap-transport + Arrakis-framing + RDMA-registration-is-the-capability fusion the five-lineage literature pass confirms unoccupied: the closest *primitive*, Fuchsia's IOBuffer, is logging-only; the closest *property-set*, Arrakis, is NIC-hardware-enforced). Its central hazard is the famous io_uring `ubuf_info` buffer-lifetime race: a registered payload page reused before the LAST of {netd stack, NIC DMA, peer ACK} is done → in-flight-page UAF / cross-Proc corruption (the `F_NOTIF` two-CQE contract releases the I-30 pin at notification-terminal, not op-terminal) — exactly the subtle class that benefits from machine-checked exploration. **Model-first**: `specs/weft.tla` (clean + the buggy cfgs `premature_release` / `recheck_per_op` [the reviewer-attack per-packet re-check] / `ring_toctou` / `share_outlives_flow`) is **LANDED at Weft-1** (`d42e91b`+; TLC-green model-first: the clean cfg [13 invariants, 1412 distinct, depth 22] + the `EventuallyReleased` liveness witness + the four buggy cfgs, each a counterexample on its named invariant — `premature_release`->`PinHeldWhileInFlight`, `recheck_per_op`->`NoPerOpMediation`, `ring_toctou`->`DescPinnedToSnapshot`, `share_outlives_flow`->`ShareBoundedByFlow`); the impl is validated against it across Weft-2..7 (`specs/SPEC-TO-CODE.md::weft.tla`). Re-enabled for THIS surface only; the broader suspension stands elsewhere.

**RE-ENABLED for the debugger stop/continue/step state machine (user-directed, 2026-07-14; Go IDE Stage 8a, I-39).** The sixth instance of re-enabling point (a). The kernel debug surface (`docs/DEBUG-FS-DESIGN.md`) lets a debugger stop an EL0 target at the EL0-return-tail checkpoint, read/write its registers + cross-Proc memory, single-step it, and walk its unified user->kernel stack — bounded by I-39 (debug authority = namespace + the owner-or-`CAP_DEBUG` two-axis gate). Its central hazard is an SMP wait/wake race on the **most bug-prone lineage in the tree** (#788/#806/#860/#809/#811/#68 — the death path): a stop request racing a group-terminate/kill, a resume racing a detach or the target's death, a lost or double wake of a parked thread — exactly the class the tests are structurally blind to and that machine-checked exploration catches (the deep-smp-review / death_wake precedent). The sharp correctness line — a stop is observed at the EL0-return tail for a RUNNING thread (parks-and-reparks, preserving an in-progress syscall) OR, **since 8c-2 (the stop-of-a-sleeper)**, via a nested stop-detour INSIDE `sleep()`/`tsleep()` for a SYSCALL-BLOCKED sleeper (the multi-thread-Go-target fix: an idle futex-parked M never reaches the tail on its own, so without the detour the target could never become fully-stopped and a blocking `stop` hangs) — in BOTH cases the `#811` death check PRECEDES the stop (the stop-detour is gated `r != &debug_rendez` and the die-check fires first on wake, so a death UNWINDS the syscall while a stop parks-and-reparks it), ordered AFTER `el0_return_die_check` so **death always wins over a stop** — is a model obligation, not a comment. **Model-first**: `specs/debug_stop.tla` (clean + the buggy cfgs `park_before_die` / `lost_stop` / `double_wake` / `strand_on_debugger_death`, each a counterexample on its named invariant — NoLostStop, DeathWinsOverStop, NoEL0AfterStopped, ExactlyOnceResume — plus the `EventuallyResumed` NoStrand liveness witness that a debugger's detach/close/death always resumes the target) is written + TLC-green BEFORE the 8a-1 impl; the impl is validated against it (`specs/SPEC-TO-CODE.md::debug_stop.tla`). **8a-2c added the 5th invariant `StopImpliesOwned == sflag => attached`** (the per-Proc stop flag is set only while a debugger owns the slot) + the `FaultStop` action + the `fault_stop_ungated` buggy cfg — the SA-1 fix (a hardware bp/wp/step fire must deliver the stop under `g_proc_table_lock` gated on `debug_owner != NULL`, via `proc_debug_fault_stop`, exactly `RequestStop`'s attach gate; the pre-fix EC path set the flag ungated → a fire racing a detach stranded the debuggee). Re-enabled for THIS surface only; the broader suspension stands elsewhere.

**RE-ENABLED for union mounts (user-directed, 2026-09-02; the UM arc, I-28/I-3).** The seventh instance of re-enabling point (a). The union-mounts arc grows the v1.0 resolver's mount-table walk into the full Plan 9 union semantics ARCH 9.5/9.6 declares (`docs/reference/18-territory.md` had MBEFORE/MAFTER/MCREATE "recorded but treated as append; union walking Phase 5+"). Its central hazards are ORDERING (a mis-ordered union searches the wrong source first -> a shadowed binary or a wrong `/bin/sh`) and the resolver's per-component union walk on the most privilege-load-bearing surface in the tree (`kernel/stalk.c`, an I-28 boundary) -- exactly the class where a mis-modeled first-hit/dedup rule benefits from machine-checked exploration. **Model-first**: `specs/territory.tla` UPGRADED (mounts set -> ordered `morder` sequences + `holds` contents) with the four union invariants (`OrderCorrect`/`WalkFirstHit`/`ReaddirDedupFirstWins`/`CreateTargetCorrect`) + their buggy cfgs, TLC-green (clean 2,032,452 distinct, diameter 9; each buggy cfg a counterexample on its named invariant, discrimination-checked against the specific invariant) BEFORE the UM-3/4/5 impl; the impl (mount ordering + `mount_members` + the stalk union walk + union readdir) is validated against it. Re-enabled for THIS surface only; the broader suspension stands elsewhere.

**RE-ENABLED for the fork-propagating legate scope (user-directed, 2026-09-07; the Imperium arc IM-2, I-25 strengthened / I-2).** The eighth instance of re-enabling point (a). `specs/imperium.tla` is RESERVED and lands BEFORE the IM-2 impl (`docs/IMPERIUM-DESIGN.md` 11.4): Procs with `scope` (0 = none), `root`, `propagating`, `caps` (the elevated set that flows), `alive`/`terminating`; actions `Redeem(p, propagating)` (a fresh scope iff `scope[p] = 0`; a PROPAGATING redeem refused iff `scope[p] # 0`; a further non-propagating redeem ORs caps and keeps the tag), `Fork(parent, child)` (the child joins the parent's scope; caps flow iff `propagating[parent]`; refused iff the parent is terminating), `Terminate(scope)` (root death / expiry / abdicate: every tag holder is marked terminating, then dead). Invariants `NoElevatedOutlivesScope`, `FlowOnlyUnderPropagating`, `OneScopePerProc` (+ as landed: `ScopeTraitsSetOnce`, `MembersNeverRoot`, `PropagatingIsScopeWide`, `FlowNeverWidens`, the `ScopeEventuallyEmpty` liveness). Buggy cfgs `imperium_buggy_straggler` (Fork skips the terminating check), `imperium_buggy_retag` (a second redeem allocates a fresh scope -- the A-4a F2 shape), `imperium_buggy_flow_without_flag` (caps flow under a non-propagating scope -- the v1.0 strip removed), `imperium_buggy_nest` (a PROPAGATING further redeem admitted -- added at the build). Why re-enabled: the fork-vs-teardown race and the nested-redeem re-tag are exactly the interleavings a model checker finds and prose reasoning talks itself past. **LANDED 2026-09-07 with IM-2**: the module went through TLC before the kernel was touched; the first run showed the retag cfg tripping on a root re-tagging ITSELF, two steps deep, so `NoElevatedOutlivesScope` was re-keyed on the ANCHOR root's identity (captured at the join) and the trace became the member escape. The rows:

| Spec action / invariant | Code |
|---|---|
| `RedeemFresh(p, G, prop)` | `kernel/devcap.c::cap_redeem_grant_for_writer` (the CLEARANCE arm, under `g_proc_table_lock`) -> `kernel/proc.c::proc_become_legate_locked` FRESH arm: `legate_scope_alloc` + `legate_caps = G` + `legate_flags = prop` written before the `legate_scope_id` RELEASE store; `PROC_FLAG_LEGATE_ROOT` |
| `RedeemFurther(p, G)` | `proc_become_legate` FURTHER arm (`legate_scope_id != 0`): caps OR'd; tag, root status, `legate_caps`, `legate_flags` kept; `legate_valid_until` = the earlier nonzero |
| the refused PROPAGATING further redeem (no clean action; `BuggyRedeemNest` is admitting it) | `cap_redeem_grant_for_writer`: `writer->legate_scope_id != 0` with `CAP_GRANT_FLAG_PROPAGATING` -> -1 WITHOUT consuming; `proc_become_legate`'s defensive twin |
| `Fork(parent, child)` / `Flow(parent)` | `kernel/proc.c::rfork_internal`: `pscope` ACQUIRE-loaded first; `flow = legate_caps iff LEGATE_FLAG_PROPAGATING`; `child->caps = (parent & mask) & ~(CAP_ELEVATION_ONLY & ~flow)`; the tag inherit keyed on `pscope`; `child->legate_caps = flow & child->caps` |
| `ForkOK(parent)` (the straggler close; `BUGGY_STRAGGLER` is its absence) | `rfork_internal`: `parent->group_exit_msg` ACQUIRE-loaded under the SAME `g_proc_table_lock` hold as `proc_link_child`; set -> `rfork_rollback_unpublished` + -1 |
| `Exit(p)` / `Die(p)` + `Swept` | `proc_become_zombie_locked` -> `proc_legate_teardown_if_root` (the tag walk under `g_proc_table_lock`; `proc_group_terminate` each member) |
| `Terminate(p)` | `proc_group_terminate` (the flag; the death at `el0_return_die_check`) |
| `Expire(p)` | `el0_return_die_check`'s `legate_valid_until` arm (`proc_for_each(legate_teardown_cb, except = NULL)`) |
| `NoElevatedOutlivesScope` | the union of the above; runtime witnesses `proc.rfork_refused_while_terminating`, `devcap.imperium_nest_refused`, `devcap.further_redeem_keeps_scope` |
| `FlowOnlyUnderPropagating` / `FlowNeverWidens` | `caps.rfork_flows_under_propagating_scope` / `caps.rfork_no_flow_without_propagating` / `caps.rfork_flow_bounded_by_mask` |
| `OneScopePerProc` / `ScopeTraitsSetOnce` / `MembersNeverRoot` / `PropagatingIsScopeWide` | `devcap.further_redeem_keeps_scope` (tag + traits kept) + `devcap.imperium_nest_refused` + the rfork inherit (`caps.rfork_inherits_legate_scope`: the ROOT flag never inherits) |

**RE-ENABLED for the page-accounting conservation law (B-1a', 2026-09-23; ARCH 6.5 "Capacity, and the I-32 default").** The ninth instance, and the first applied to an ACCOUNTING law rather than a state machine. The B-1a holotype audit's F5 (an orphan-slot over-charge after a D-3b window inside a touched lazy mapping) and the pre-B-1a piece-detach bug it echoed were one defect twice: a path that unmaps a slot without first releasing it, in a system whose free (`burrow_free_internal`) is Proc-agnostic and so can never refund. The second occurrence is the trigger. `specs/capacity.tla` states the law -- `ChargeConserved` (page_count == the resident count) and `NoOrphan` (a resident slot is always mapped) -- with the range detach and the MAP_FIXED replace as actions, one buggy cfg per historical shape, and B-1a''s `vma_detach_range_in` / `vma_replace_range_in` were written to it (the release BEFORE the geometry change; replace = detach + insert). The map, the gate (`specs/check-capacity.sh`) and what the model does not cover are in the `capacity.tla` section above.

**RE-ENABLED for the caught-note target (user-directed, 2026-10-12; ARCH 8.8.3, I-9 / I-19).** The tenth instance. The operator voted that a process-directed caught note goes to a running thread, then main, and that a sleeper is woken only when none can take it; the walk therefore designates one thread, and that designation must be handed back when its thread blocks in a wait that will not unwind, exits, or reaches its tail. That hand-off is a no-lost-wake protocol among five parties (the poster, the designee, its peers, the tail, the exit), and the item-11 claim race it replaces was found by an audit, not a test; the operator chose "Model it". `specs/caught_target.tla` was written before the code, with one buggy cfg per defect the design must not have. The map, the gate (`specs/check-caught-target.sh`) and what the model does not cover are in the `caught_target.tla` section above.

**RE-ENABLED for offer and claim (B-4, 2026-12-22; ARCH 18.6, I-4 / I-9 / I-32).** The eleventh instance. The operator voted the design with its models as stage 2, before any kernel code: `specs/mycelium.tla` (what a crossing is, what ends an offer, who is counted), `specs/hypha.tla` (one direction of the channel and its wake-ups) and offer, claim and drop in `specs/handles.tla`. The bindings are owed by the kernel commits.

---

## syscall_irqs.tla — ARCH 8.12 (model-first; the impl binding lands WITH the code)

Written before the code, per the spec-first re-enablement recorded in ARCH
8.12. There is therefore **no action-to-source mapping yet, and this section
says so rather than inventing one** -- the binding table below is filled in by
the implementation commit, which is also where each action gets its
cross-reference comment.

| action | binds to (OWED at the impl commit) |
|---|---|
| `Svc` | `arch/arm64/vectors.S` -- the SVC vector's `msr daifset` at exception entry |
| `EnterBody` | the NEW marker set + the unmask, inside the SVC body |
| `Tick` / `PreemptCheckIrq` | `preempt_check_irq` + its NEW early return on the marker |
| `VoluntarySleep` | `sched()` from `sleep` / `tsleep` -- unchanged by this chunk |
| `LeaveBody` | the re-mask + marker clear, BEFORE `.Lel0_sync_return` |
| `TailPreempt` | the #107 syscall-return preempt in the EL0-return tail |
| `OpenEretWindow` / `Eret` | `arch/arm64/vectors.S:126-131` KERNEL_EXIT -- ELR/SPSR then `eret`, under an INHERITED mask |

**What the model does NOT carry, said here so a green reads no larger.** One
CPU, one thread. No locks -- the reconnaissance measured zero sites where a
plain lock is taken by both a syscall path and a same-CPU IRQ handler (ARCH
8.12), so there is nothing for a lock model to discriminate. No stack depth:
the kernel-stack bound is a MEASUREMENT (`-fstack-usage` over a DWARF-resolved
call graph), and its runtime guard is the watermark this chunk adds, not a
spec property. Nor does it carry `preempt_check_irq`'s second early return,
added at thread-model C0 (2026-10-20), for a thread that is not RUNNING: the
model has no thread state, and that return fires only in an exit tail, a few
instructions before the tail's own `sched()`. Its witness is the kernel test
`proc.exit_tail_runs_to_its_end`; `specs/check-syscall-irqs.sh` was re-run on
the C0 tree, every cfg as designed.

**It supersedes `poll_cpu.tla`.** That module's stated premise is the masked
syscall body; when this chunk lands, the premise is false and the module is
VACUOUS rather than wrong. It and its four cfgs are deleted with
`sched_preempt_point`, and `CpuGetsItsInterrupts` here is the obligation it
was carrying (`[]<>Open` there, `[]<>(~masked)` here -- the same sentence about
the same CPU).

Gate: `specs/check-syscall-irqs.sh`. Two clean cfgs pinned at 18 distinct
states each (11 as first written; the ARCH 8.1 audit close, dc77a4b06, grew the
model); six cfgs that must FAIL, each on its own NAMED property. One of
those six is not a bug but a CONTROL -- `syscall_irqs_kthread` -- whose
violation is the pass, and the gate's header says why at length, because
reading that row as a defect and "fixing" it would delete the only evidence
that the clean rows mean anything.

## tapestry_storage.tla — cooperative hidden pixels (October 4)

Scope approved in cfa478824, TAPESTRY-STORAGE.md. Companion to the existing
present/slot model; it preserves that model's DMA, composition and retirement
obligations. Model first: no production implementation in this checkpoint.

Two never-reused generations and three visibility epochs explore 287 states,
depth 20. Client, server, backend and scanout holders are distinct. All seven
mutants fail their named safety invariant: stale offers (OfferFresh), old fids
(FidFresh), resume after destroy (NoResurrection), release under a mapping
(ClientBacked), release under backend work (DeviceBacked), suspension while
bound (SuspendedUnbound), and publishing before full paint (FirstFrameComplete).
`specs/check-tapestry-storage.py` verifies exact verdicts and the clean fingerprint.
No fairness or eventual-resume claim: unavailable memory/device can refuse reveal.

The client drain is structural in this companion, discharged by tapestry_present's
existing RecycleGate and completion proof. Allocation refusal is stuttering;
Abort models partial resume setup. Visibility actions invalidate older offers.
The finite counters stop; they never wrap. Geometry, 9P encoding, SAK control
progress and exact native mapping accounting remain implementation/runtime tests.

## loom_service.tla — private service lifecycle (AS-0, October 4)

Approved ASYNC-SERVICE-LIFECYCLE.md, scripture4722f34e8. Model-before-runtime:
no action is claimed to bind to a live private handler yet. AS-1/2 must add the
actual source binding for Admit, completion commit, Abort, Finish, Retire and
reuse. Existing legacy Loom specs remain binding for their paths.

One slot/two incarnations, a one-entry CQ and independently retained peer refs:
5,828 states, depth28, seven named safety/temporal counterexamples. Run
`specs/check-loom-service.py`. No peer fairness; local execution/CQ draining are
weakly fair. Terminal result commit is distinct from later CQ delivery. See
vault/specs/spec-loom-service.md for blind spots; byte encoding is checked by
`tools/check-loom-service-abi.py`, not this model.

## loom_service_buffers.tla — explicit payload leases (October 4)

Scripture30695b43e, ABI3eb14ae73. Claim reserves a member; Reply commits bytes
and a pending MORE; Deliver publishes CQE+receipt; Ack releases only CQ capacity;
Return releases the exact payload; Stop/Finalize/Retire terminate scope work
without consumer/peer progress. Reuse represents fully released pool replacement.
These actions are design obligations, not claims of current handler coverage.
AS-2 must add actual-source bindings as each runtime transition is introduced.

Two clean configurations:464 and6416 states; eleven named mutant failures.
Run specs/check-loom-service-buffers.py. No fairness on reply, delivery, CQ ack,
payload return or peer close. Only local cleanup is weakly fair. One stream,
no physical alias/weak-memory proof; see spec-loom-service-buffers for bounds.

The pool core now binds Claim to loom_pool_claim, Reply's metadata commit to
loom_pool_commit, Deliver's metadata transition to loom_pool_deliver, Return
to loom_pool_return and Stop's member release to loom_pool_release_busy in
kernel/loom_service_pool.c. Actual payload copy, paired shared-CQ publication,
cancellation locking and scope Finalize/Retire remain owner integration gates.
No new core helper reads CQ head.

## loom_service_index.tla -- indexed CONNECT lifetime (October 9)

The companion to loom_service.tla refines its atomic Connect/Retire transitions
into prepared storage, index installation, native publication, accept wake,
entry pins, local abort, terminal delivery and unlink/final release. Two
incarnations, up to two pins and one owner yield89 reachable clean states; six
named counterexamples detect missing installer root, exposed installing state,
publication after abort, collection under a live entry, collection before a
terminal is delivered and stale incarnation lookup. The existing lifecycle
model separately checks5828 states and peer-independent retirement liveness.

Prepare binds to loom_private_connect_prepare; Install/Publish/WakeDone to
loom_engine_adopt and loom_private_connect_publish across Ll/unlocked accept
wake; Get/Put to loom_engine_get/put; Abort to loom_engine_abort; LocalAbort to
loom_private_connect_step after actual cursor abort; Deliver to
loom_private_post_terminal (or detached discard); Collect/Free to
loom_engine_collect + loom_private_connect_release; Reap to
loom_private_connect_reap. Metadata and request pins are separately checked by
actual-C fixtures. Run tools/check-loom-service-index.py --logs <fresh-dir>.
No claim of C weak-memory correctness, allocator behavior, wire/parser safety,
whole-ring close queue progress or multi-scope fairness from this finite model.
Those require separate source review, native witnesses and runtime gates.

## handle_slots.tla -- descriptor numbers under a call that can fail after it knows its number (2026-10-14, vote 10)

| Spec | Code | Notes |
|---|---|---|
| `CTake` (correct arm) | `kernel/handle.c::handle_reserve`, `handle_dup_common` | the lowest free number becomes RESERVED, or a dup's; the look at the numbers and at the source shares the hold |
| `CLook`, `CGrow`, `CNoPage` | `free_number_locked` naming a missing block, then `table_grow` with the lock dropped, then the loop from its top | `ENOMEM` changes nothing |
| `CBadSource` | `handle_dup_common`, `handle_dup_to_checked` | a source closed before either look is EBADF |
| `PGrow` | `table_grow` by any other maker of a number | a block a peer made first is kept, and ours is freed |
| `CInstall` | `handle_install_reserved`, `handle_dup_into_reserved` | fills only this call's reservation |
| `CUnreserve` | `handle_unreserve` | a failed call returns its number |
| `PClose` | `handle_close` | a reserved number is not live: EBADF |
| `PAlloc` | `handle_alloc_cloexec`, `handle_reserve`, both by `free_number_locked` | both want magic 0 |
| `PDup3` | `handle_dup_to` | a reserved target answers `HANDLE_DUP_TO_BUSY` (the phenotype's EBUSY) |
| `CTake` + `CFailByNumber` (BUGGY_CLOSE_BY_NUMBER) | the twelve pre-sweep sites | `handle_slots_buggy_close_by_number.cfg` (NoForeignClose) and `handle_slots_buggy_published.cfg` (FailedPublishesNothing) |
| `PDup3` without the refusal (BUGGY_DUP3_TAKES_RESERVED) | -- | `handle_slots_buggy_dup3.cfg` (InstallFillsOwnReservation) |
| `CTakeStale` filling the first look's number (BUGGY_STALE_NUMBER) | -- | `handle_slots_buggy_stale_number.cfg` (NoPeerOverwritten) |
| `CTakeStale` without a second look at the source (BUGGY_STALE_SOURCE) | -- | `handle_slots_buggy_stale_source.cfg` (SourceLiveAtTake) |

The growth is modelled for one call. Two calls growing at once each look again,
so each is this call beside a peer; a fork's copy, which looks and copies in one
hold, and the freeing of the blocks after the owners are not modelled (kernel
tests `handles.grow_*`).

The model has one failing call and one peer thread; the sites, the finish
policy and the vivarium shells are in the sub-kernel-handle /
sub-kernel-syscall-dispatch / sub-kernel-vivarium dossiers.

What the clean cfg does NOT show. It holds NoForeignClose and
FailedPublishesNothing by construction: with the buggy arm off, no action
writes a number the call does not own, so those two invariants are guards
against the buggy arms, not evidence about the clean one (InstallFillsOwnReservation
and the dup3 refusal are the clean cfg's real content). The peer never
reserves, so two reserving calls racing for one number are argued (each
reservation is taken under the table lock) rather than modelled. The vivarium
socket table's rows and the lock order between its lock and the handle table's
are outside the model entirely: the order is held by the leaf guard
(`spin_leaf_refuse` in every handle-table acquire, `socktab_lock` marking the
socket table's holds), which extincts on the first inverted acquire.

## mycelium.tla -- offer and claim (B-4, model-first, 2026-12-22)

Written before the code, for `docs/BROWSER-IPC-DESIGN.md` section 6 and ARCH
18.6.

| action | binds to |
|---|---|
| `MakeHypha`, `MakeWater` | `sys_hypha_for_proc`, `sys_waterhole_for_proc`; the count against the maker's limit (`held_charge_locked`) |
| `Dup`, `Close`, `Spawn`, `Exit` | the handle table's own paths, with the count kept beside the table. `Close` and `Exit` also end the offers the process made: `mycelium_left_locked`, from `held_leave_locked` and `handle_table_free` |
| `Offer` | `mycelium_offer` |
| `Claim`, `Drop` | `mycelium_claim`, `mycelium_drop`. A claim is ONE step here: the code allocates first and then checks, counts, installs and removes the offer in one hold of the claimer's table and the box. When the table must grow (`-T_E_AGAIN`), that hold has changed nothing: both locks go, `handle_group_grow` makes a block, which is no state of this model, and the next hold checks everything again. So a claim is the one hold that succeeds or refuses |
| (no action) | `mycelium_claim`'s first look, which judges the offer, names its maker's claims on the memory accounts and lets go of the locks to make the claimer's own (MM-2, `retain.tla`). It changes nothing that is in this model, and the hold that is `Claim` finds the end, its box and the offer again |
| `Settle` | `mycelium_release`, a work list: ending an offer can close an end, which ends the offers waiting there (`offer_box_shut`) |

| property | what it says |
|---|---|
| `CrossesOnlyByRule` | I-4: a file enters a table because its owner made it, at birth, or from an offer at an end its new owner holds |
| `RightsOnlyShrink`, `OffersCarryTransfer` | I-6, and the transfer right |
| `NoLeak`, `NothingOutlives` | I-4's last sentence: nothing exists that no living process can reach, and nothing is left when all are gone |
| `OffersHaveReceiver` | the receiving end's close ends what waits there |
| `Paid`, `WithinLimit` | section 9: some living process holds every object; nobody holds more than the limit |
| `GroupsStayWhole` | a group is claimed whole |

**What the model decided.** The design's first version also refused an offer that
would close a loop of hyphae. `SENDER_RULE` and `LOOP_RULE` are switches here.
With the first alone every law holds (`mycelium.cfg`), in a state space where two
processes do offer two hyphae into each other (`mycelium_loops_form.cfg`). With
neither there is a leak (`mycelium_buggy_no_rules.cfg`). With the second alone
nothing leaks (`mycelium_loop_rule_only.cfg`), but nobody living pays
(`mycelium_buggy_loop_rule_only_unpaid.cfg`). The operator removed the refusal
(vote 13, 2026-12-22). It has to come back if offers may ever outlive their maker.

**What it does not show.** `Settle` is a recursion in the model. In the kernel a
release must work from a list, because a program chooses how long a chain of
hyphae inside hyphae is.

Gate: `specs/check-mycelium.sh`. Clean counts (distinct / generated):
- `mycelium`: 406,955 / 11,749,551
- `mycelium_limit`: 17,530 / 359,606
- `mycelium_rights`: 377,169 / 13,882,061
- `mycelium_group`: 108,206 / 2,169,920
- `mycelium_loop_rule_only`: 80,629 / 1,686,797

## hypha.tla -- one direction of a hypha (B-4, model-first, 2026-12-22)

`docs/BROWSER-IPC-DESIGN.md` section 4, I-9. What is new against `pipe.tla`:
sleeping writers wait for different amounts of room, so a wake given to one
waiter can be lost while another could have gone on. The rule stays wake-all,
look again.

| action | binds to |
|---|---|
| `Write`, `WriteSleep`, `WriteRefused` | `kernel/hypha.c::devhypha_write`: `queue_fits` then `queue_put` under the lock, `poll_block_locked` on the end's own list, `-T_E_PIPE` |
| `Read`, `ReadSleep`, `ReadEnd` | `devhypha_read`: `queue_take` (one message at most, a short read leaves `left`), the same wait, 0 at the end |
| `PollWritable` | `devhypha_poll`: `queue_fits` for `msg_max` |
| `Leave`, `Shut` | `end_shut`: `closed`, the queue it read dropped and freed. `Shut` is its call from `devhypha_fd_close`, the last descriptor's close with calls still running in the end; `Leave` is a death or a close with none |
| `ReadRefused`, `WriteRefused` | the look at the end's own `closed` that starts each turn of both loops: `-T_E_BADF` |
| `WakeAll` | `poll_waiter_list_wake` of the OTHER end's list, in each of the three after the lock drops; `end_shut` walks its own as well |

Gate: `specs/check-hypha.sh`. Clean counts (distinct / generated):
- `hypha`: 13,158 / 141,475
- `hypha_wide`: 925,931 / 11,175,727

`Shut` came after the rest. Control: with that one action taken out of `Next`, both
give the counts they had before it (7,429 / 63,356 and 606,053 / 5,808,370).

`hypha_mixed` and `mycelium_loops_form` are red on purpose and are no bugs: each
proves that the clean cfgs reach the state their model exists for.

## voucher.tla -- pages set aside for another's allocation (MM-2, 2026-12-24)

`docs/SHARED-MEMORY-ACCOUNTING.md` sections 5, 13 and 17, I-32. Two payers, two vouchers, two
server's calls and two numbers on one connection, with a limit of three pages.

| action | binds to |
|---|---|
| `Reserve` | `account_reserve`, from `kernel/voucher.c::voucher_make` |
| `Enter` | `voucher_enter`: on the list under a number that is free, or refused by an ended connection |
| `Draw` | `voucher_draw` |
| `Refused` | `sys_allocate_funded_for_proc` with no pages, or no room for the handle |
| `Spend` | `funding_spend`, that is `account_sponsor_reserved` |
| `End`, `GiveBack` | the two halves of `funding_end`: under the list's lock, then under the tree's |
| `Free` | `account_release_block` |
| `Close`, `ConnectionEnds` | `voucher_close` and `voucher_take_maker`; `voucher_list_close` |
| `VoucherEnds` | `vouchers_end` |
| `Own`, `OwnFree` | `account_admit` where a limit is set, and the refund of what it charged |

| property | what it says |
|---|---|
| `Conserved` | reserved is what the vouchers and the draws hold |
| `UsedIsBlocks` | used is the blocks that were paid for and the pages that programs took themselves |
| `WithinLimit` | the two together stay within the limit |
| `NoneAfterEnd`, `OneNumber` | an ended connection has no voucher; a number names one |

**What it shows about the code.** `funding_spend` could give the pages back and charge them again in
two holds of the tree lock, and every sum would still come out right at the end. In between another
reservation takes the room (`voucher_buggy_spend_in_two.cfg`). And `funding_end` has to look at who
pays and not at the number alone (`voucher_buggy_rest_to_number.cfg`).

**What it does not show.** The page budget of the program that made a voucher (`struct
voucher_maker`): its count moves with `Conserved`'s sum, one maker instead of one payer, and the
host model compares it after each step. Nor the capacity pool, which `account_reserve` charges beside
the account and which holds the pages until they are given back or their block is freed: an atomic
count that moves with `reserved` plus `used` and that no lock here covers. The host model compares it too.

Gate: `specs/check-voucher.sh`.

## retain.tla -- the claim on memory that others can keep (MM-2, 2026-12-24)

`docs/SHARED-MEMORY-ACCOUNTING.md` section 16, I-7 and I-32. Three holders, two objects
of different sizes, a fixed tree of four accounts.

| action | binds to |
|---|---|
| `Create`, `Reach` | a kernel call's own reference, before anybody can find the object through it |
| `Take` | `kernel/retain.c::retain_take`, with `retain_prepare` before it; `retain_hold_new` for a claim that several references share. Its guard `Fits` is `chain_fits`, in the same hold of the tree lock as the claim |
| `Publish` | the slot, the mapping, the binding or the registration: `handle_fill_locked`, `vma_retain_in`, `weft_share_register`, `loom_claim_bufs` before a set is shown |
| `Name`, `Drop`, `Settle` | `retain_name`, the holder's own drop, `retain_settle`. In a handle table all three are `slot_left`; for a mapping the name is the hold, `vma_free_deferred` drops the mapping's share of it, and `vma_dead_finish` settles what that ended |
| `ObjectGone` | `retain_object_gone`: `burrow_free_internal`, `kobj_dma_free_internal`, `hypha_free` |
| `GiveUp` | `retain_prepare` refused, `retain_take` found no room under a limit, or a call failed before its claim |
| `Look` | the first look of `mycelium_claim` (`claim_look_locked`): `handle_claim_name` on the maker's table |
| `From`, `LookGiveUp` | `retain_from`, with memory and room, and without |
| `Install`, `Miss` | the second look (`claim_locked`): the group installed and the name given back, or the claim settled |
| `ProcGone` | the last Proc of an account; its claims in others' hands, an offer being released say, keep the account |

| property | what it says |
|---|---|
| `NoUnchargedHolder` | while a published reference exists, its account and every ancestor has paid |
| `OncePerAccount` | an alias costs nothing, a parent pays the union |
| `NoLeftover`, `UnitsFreed` | no claim without a holder, no record without a claim or an object |
| `AccountsLive`, `NoUseAfterFree` | what a settle reads still exists |
| `Paired` | no settle finds its claim missing (`account_count_unpaired`) |
| `WithinLimit` | no account keeps more than its limit, the ancestors' included (step (e); asked in `retain_limit.cfg`, where the limit is less than all the objects together) |

**What the model decided.** The reference that a name takes on the unit was put in for
paths that forget to claim. Without it every law still holds as long as nobody else pays
through the name (`Look` taken out of `Next`: 64,000 states, green). An offer's claimer does: it
pays after the maker has settled and the object has gone, and `retain_name_no_ref.cfg` is a use after free.

**What it does not show.** That the offer found by the second look is the one that was
judged; the kernel tests ask that (`mycelium.the_offer_may_go_between_the_looks`). The
memory order of names and frees, which take no lock. A claim that several references share
(`struct retain_hold`): the model's holder has one reference to its claim, so it cannot show a piece
of a mapping or an operation of a ring that puts a share it never got, or that the last of them is
the one that settles. A limit lowered below what an account keeps: every account has the same one, for good; `retain.past_a_limit_is_refused_whole` lowers it. `retain.a_hold_is_one_claim_for_many`, `dma_map.buffer_pays_retention` and the
Loom tests ask that, and `retain_hold_get` and `retain_hold_drop` stop the machine at a count that
was already nothing. An object that changes its size, which stops it too.

Gate: `specs/check-retain.sh`. Clean counts (distinct / generated):
- `retain`: 130,144 / 714,207
- `retain_unclaimed_fork_is_counted`: 78,928 / 399,771, with one object. With two it was green once
  (1,467,752 / 7,862,695, three and a half minutes), and its law is about one record.
- `retain_limit`: 90,670, a limit of two pages for objects that take more together. The two clean cfgs above
  have a limit nobody reaches, and their counts did not change with the guard.
## srv_again.tla -- a mount finds its service again (operator vote 226, model-first, 2026-12-25)

`docs/NET-SUPERVISION-DESIGN.md` sections 4 and 7, I-9. The record that all
sessions made from one opened `/srv` name share: `next`, `busy`, the waiters.
One action is one critical section under its lock; the handshake lies between
two of them.

| action | binds to |
|---|---|
| `TakesNext` | `kernel/9p_attach.c::again_next`: the newest session's root, if its server is there |
| `Sleeps` | `p9_attached_again`: on the list first, then `busy` under the lock, then `tsleep_noteintr` |
| `Elect` | the same look with `busy` clear: it sets it. With no post of the name `devsrv_open_again` answers at once, which the model folds into the look |
| `ShakeOk`, `ShakeFails`, `ShakeLimit` | `again_open`: one way out, which sets `next` or counts a time limit, clears `busy` and wakes the list |
| `Stop`, `Resume` | a debugger's or a job's stop on the walker's Proc and its end; neither is owed |
| `GivesUp` | `client_stop_gives_up`: a stop ends the opener's handshake at its first sleep, in Tversion's exchange or in `client_debug_stop_park`; `again_open` goes its one way out, and `proc_stop_sleeper_park` is `parked` |
| `Killed` | a death or a caught note, in the wait (`TSLEEP_INTR`, `TSLEEP_NOTEINTR`) or in the handshake, which returns through the same way out |
| `Post`, `Dies`, `Breaks` | the service posted; its poster dead; one connection broken while the server lives (`p9_client_is_gone`) |

The mount table is not in it. `mount_source_replace` is an unmount and a mount
of each entry in one hold of `ns_lock`, with `mount`'s own cycle check, so what
it reaches `territory.tla`'s two actions reach.

Gate: `specs/check-srv-again.sh`. Clean counts (distinct / generated):
- `srv_again`: 243,583 / 982,024, two stops, with `Ends`
- `srv_again_four`: 1,695,211 / 6,853,139, one stop, safety alone

## srv_drain.tla -- a server's answers are always read (docs/SRV-DRAIN-DESIGN.md, 2026-12-23)

I-9, I-29. A server that waits for room in a connection the kernel's 9P client
reads marks it and rings the poll pump thread, which reads for it while nobody
else does. Written with the code; `loom_role.tla` stays the model of the
role's handoff.

| action | binds to |
|---|---|
| `STake`, `SWrite` | `srvconn_server_send_blocking`: `chan_produce`, one piece at a time |
| `SAsk`, `SWalk1` | `chan_mark_starved`: under `ch->lock`, over a full ring, the mark and the count; then the bell |
| `Fell` | `chan_ring_read`: the last byte takes the mark down (`chan_unmark_locked`), as `srvconn_teardown` does (`Destroy`) |
| `SWake`, `SIntr` | `tsleep_noteintr` on `wrendez`: room or eof; a note or a death |
| `THook` | `dev9p_poll_service_once` samples `g_dev9p_poll_gen` (`lflag` is "the generation moved") |
| `TLook` | `dev9p_poll_collect_clients` -> `p9_attached_each_starved`: `attached_tryref` under the registry's lock |
| `TPump`, `THookC`, `TPark`, `TRelease` | `p9_client_reader_pump_ready`, `p9_client_reader_hook`, `dev9p_poll_park_cond`, `dev9p_poll_release_clients`; after the hook, whether the mark still stands |
| `SubmitSync`, `Elect`, `ReadOne`, `HandOff`, `Kill` | `client_wait`, its reader loop, `client_handoff_reader_locked`, the death arm with its Tflush |
| `Doom`, `Destroy` | the last `p9_attached_unref`; `attached_destroy_inner` (off the registry, then hung up) |
| `Unasked`, `Link` | frames behind the Rattach; `attached_ctl_link` in `p9_attached_create`, and its bell if the mark stands by then |
| `Close`, `Latch` | `srvconn_teardown`: `SRVCONN_STATE_TORN` first, then the eofs and the mark under the rings' locks, then the wakes and the bell if a mark stood |
| `CallerDies`, `ThreadDies` | `client_mark_dead_locked` over a malformed frame or an EOF, with the transport's hangup |

Gate: `specs/check-srv-drain.sh` (`-workers 1` each, `LANES` of them side by side).
Clean counts (distinct): `srv_drain` 4,112,980; `srv_drain_liveness` 360,382. The eleven buggy cfgs each fire
the property their note names.

## note_break.tla -- a wait that a handler has already ended (operator vote 233, 2026-12-26)

ARCH 7.6.4 (`SYS_NOTED`, arg 2), I-9 and I-19. A thread looks at a flag that its handler
sets, and then waits; the note comes between the two. One thread goes once through one
cancellation point, another cancels it, and other notes come at any time.

| action | binds to |
|---|---|
| `Begin`, `Look`, `Svc`, `Return`, `Clear` | the C library's cancellation point (Pouch's `__syscall_cp_c`, patch 0088): its word up, the look at the flag, the call, the look behind it, and the call that never waits |
| `Enter` | `notes_break_enter`, at every call's entry (`syscall_dispatch_body`) |
| `Handle` | `notes_handler_mask_enter`, which both deliveries go through |
| `Answers` | `sys_noted_handler`: `notes_noted_restore`, and `notes_noted_break` for the third answer |
| `Breaks` | `thread_wait_breaks` in `thread_caught_note_unwinds`; `notes_call_unwound_eintr` refuses the re-issue, asked before `notes_handler_mask_enter` ends the promise |
| `Unwinds` | a wait that a caught note ends: `notes_call_rewind`, then the handler |

Gate: `specs/check-note-break.sh`. Clean counts (distinct / generated): `note_break` 261 / 488,
`note_break_data` 499 / 983. The library's half is patch 0088; `tools/test-pouch-cancel.py` runs it against a kernel of the test's own.

## wb_ager.tla -- a held run has an age (operator vote 45, 2026-12-28)

LARDER-DESIGN 12.7, I-9. The kernel holds what a program appends to a file, and one thread has it
flushed a second after its first byte. That thread sleeps without an end while nothing is held.

| action | binds to |
|---|---|
| `Begin`, `Second` | `wb_write_prepare`: the first bytes and `wb_since` under `wb_lock`; `wb_ager_arm` behind the unlock |
| `FlushStart`, `FlushLands`, `FlushGivenUp` | any other flush of the run (`wb_flush_try_locked`: `wb_flushers` up; down with the run retired or lost; down with it kept, for a caught note or a death) |
| `Clear`, `Look`, `Looked`, `Wake` | `dev9p_wb_ager_main`: the flag down, `wb_sweep` over the holders' registry, `tsleep` to the time it found or `sleep` until armed |
| `LookAir` | `wb_sweep`: `wb_flushers` is not 0, so no job, and a look again a second later |
| `LookQueue`, `LookRefused` | `wb_sweep`: `wb_aging` up and `lock_flush_give`; its refusal takes the mark down and looks again a second later |
| `JobStart`, `JobTakesOver` | `dev9p_lock_flush_job_run`: the flush and `wb_aging` down, in one hold of `wb_lock` at its end. A closer's flush ends its run, landed or lost |
| `JobWaits`, `JobOver` | the same job behind another's flight (`wb_flight_wait_locked`); `met` is `wb_run` as it was when the job came |
| `JobArms` | its `wb_ager_arm`, behind the unlock, for a run begun meanwhile |

Gate: `specs/check-wb-ager.sh`. Clean count: 164,759 distinct. The six buggy cfgs each fire `NoneForgotten`.

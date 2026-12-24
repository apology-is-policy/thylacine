# Thylacine OS — Vision

**Status**: Phase 0 draft, 2026-05-04. This document is the root of all subsequent design decisions; every claim is contestable while it remains in draft, and binding once committed.
**Companion documents**: `COMPARISON.md`, `NOVEL.md`, `ARCHITECTURE.md`, `ROADMAP.md`.

---

## 1. Mission

Thylacine is a Plan 9-heritage operating system targeting ARM64, designed to be a real OS — not a toy, not a research prototype. It is built on three convictions, an unwavering commitment to state-of-the-art implementations from the first commit, and a refusal to ship anything primitive in the name of expedience.

The three convictions:

1. **Plan 9's ideas were correct.** The territory model, the "everything is a file" philosophy taken seriously rather than superficially, and per-process territories as the primary isolation primitive — these are better ideas than what Unix evolved into. The industry walked away from them. Thylacine doesn't.
2. **The shell is sufficient as a UI.** A graphical windowing system is not a prerequisite for a capable, pleasant computing environment. A shell that renders images, plays video, and composes interfaces from synthetic filesystems can do everything a modern user needs, without the complexity tax of a compositor, a scene graph, or a display server.
3. **The filesystem is the OS.** Stratum — Thylacine's native filesystem — is not an afterthought. It is the storage substrate the OS is designed to run on: COW, formally verified, post-quantum encrypted, 9P-native. The OS and the filesystem share a design philosophy and a protocol.

The fourth, methodological conviction — the one that binds the project at every level — is that **complexity is permitted only where it is verified**. Maximum implementation rigor, formal specifications for every load-bearing invariant, adversarial audit before every invariant-bearing merge, and no shortcut implementations even when "we'll fix it later" would save weeks. Stubs and primitive implementations exist only when they make the overall roadmap cleaner — never when they merely defer work.

The name **Thylacine** is intentional. The thylacine (*Thylacinus cynocephalus*) was a marsupial apex predator declared extinct in 1936 — beautiful, functional, lost not because it failed but because the world stopped making room for it. Plan 9 is the thylacine of operating systems: declared dead, occasionally glimpsed alive in the infrastructure of the systems that replaced it (9P in WSL, in container runtimes, in distributed systems, in QEMU's virtfs). Thylacine OS asks: what if it had lived?

---

## 2. The naming family

Names in this project share an emotional register: words that carry longing for something that cannot be again, returned to as if it could.

| Component | Name | Meaning | Pronunciation |
|---|---|---|---|
| Operating system | **Thylacine** | The lost animal; the unlived future | *thigh-luh-syne* |
| Filesystem | **Stratum** | A record of a different time, preserved in layers | *strah-tum* |
| Textual environment | **Aurora** | The first light; aurora australis, the southern (Tasmanian) sky; a glow | *uh-ror-uh* |
| Graphical environment | **Halcyon** | The calm before; the impossible return | *hal-see-on* |
| Key agent | **janus** | Two-faced; the boundary between worlds (inherited from Stratum) | *jay-nus* |

Naming is load-bearing. A project that can articulate what it is and why in three words has a soul; a project that can't, drifts.

---

## 3. Design philosophy

### 3.1 9P is the universal composition mechanism

This is the core thesis. **9P is not a filesystem protocol. It is the unifying compositional primitive of Thylacine.** Every kernel subsystem that exposes state or accepts commands does so as a synthetic filesystem served over 9P. Device drivers, process state, network interfaces, the video player, the key agent, administrative controls — all are 9P trees that can be mounted, browsed, scripted, and composed.

This is not aesthetic. It means:

- **One permission model** for all resources (file mode bits + territory position).
- **One IPC mechanism** (9P read/write/walk/clunk on a Spoor).
- **One territory operation** (`bind`, `mount`) for composition.
- **Drivers are userspace processes** with no special kernel privilege beyond typed hardware handles.
- **The entire system is observable and controllable from a shell** — there is no separate admin API, no separate driver-loading interface, no separate IPC framework.

Every architectural decision in this project is tested against the thesis. If a feature requires a separate composition mechanism alongside 9P, the design has failed and is reworked.

### 3.2 Territories are the isolation primitive

Each process has its own territory — its own view of the filesystem tree. Containers, sandboxes, and compatibility environments are not special kernel features: they are processes with carefully constructed territories. This is what Plan 9 had from the start. Thylacine inherits it unchanged.

A "container" in Thylacine is a process with:
- A root territory constructed from a chosen filesystem root (Stratum subvolume, OCI image extracted to a 9P server, etc.).
- A restricted `/dev/` showing only the device servers permitted.
- A private `/proc/` view (typically scoped via `rfork(RFNAMEG)` and territory pruning).
- A private set of capabilities (reduced via `rfork`).

There is no separate container runtime, no cgroups, no territories-as-kernel-feature beyond the per-process territory. Linux container images run via territory construction, not via any new kernel mechanism. This is the Plan 9 / per-connection-9P-territory model that Stratum already commits to (Stratum's NOVEL angle #8); the OS extends it to per-process.

### 3.3 The shell is the environment — two first-class lights (Aurora + Halcyon)

**Thylacine ships two first-class user environments, and the user chooses** (scope
extension 2026-06-15; `docs/AURORA.md`):

- **Aurora — the textual environment** (the *first light*). The purest expression of
  "the shell is sufficient as a UI" (§1.2): a complete, beautiful environment that is
  *only* the shell + Utopia + the native TUI suite — no window system, no compositor,
  no concession. Aurora is the *renderer* (a baked-font text grid blit to a real
  framebuffer via Tapestry, the screen-side of the VT protocol) **and** the
  *environment* (session multiplexing, a status surface, login hand-off). It serves a
  permanent audience (servers, headless-with-a-screen, power users, the
  security-conscious — no compositor is a smaller TCB), and it **de-risks the ship**:
  the v1.0-rc.1 textual fallback (§10/§11 of ROADMAP) *is* the Aurora environment — a
  designed product that ships whether or not Halcyon lands.

- **Halcyon — the graphical environment** (the *full calm day*). Not a terminal
  emulator running inside a window manager: the terminal *is* the desktop. An
  anti-window tiling environment (uniform containers — splits, vertical tab
  stacks — never overlapping, floating, z-ordered windows) whose shell panes are
  rich transcripts: proportional and monospace type mixed, output annotated with
  meaning (**Beacon**, `docs/BEACON.md`), typed objects carrying live verbs, and
  inline graphical surfaces — images, video, a running game — in the transcript
  flow. Rendered with Vulkan on the measured GPU substrate. It is served by
  `tapestryd`, the compositor-as-file-server (`docs/TAPESTRY.md` §13-18) — the
  window *system* of the old world is deleted, not the display server: one 9P
  tree, no scene graph, no window manager. Authoritative model: `docs/HALCYON.md`.
  *(EVOLVED 2026-06-08 — the compositor/client architecture — and 2026-09-01 —
  the Genera rich-text layer + Vulkan; the original "scroll buffer as the sole
  primitive, no compositor" text is preserved in §14 as the Phase-0 record.)*

Both are names for serene, beautiful times — the dawn and the halcyon days — so the
choice is "which light," never "the cut-down one vs the real one." They share the
substrate (Tapestry, the framebuffer, the Menagerie drivers, the trusted path); when
Halcyon lands it hosts Aurora terminals as windows. The choice is offered at install
and switchable later.

This is a deliberate scope choice with explicit consequences. Some applications cannot be built on this model — multi-pane IDEs, web browsers, side-by-side document editors. Those applications are out of scope (§9 non-goals). The scroll-buffer-with-inline-graphics model handles every workflow Thylacine targets: image viewing, video playback, code editing, REPL-driven development, file management, system administration, monitoring.

### 3.4 Correctness before compatibility

Compatibility with Linux/POSIX binaries is a useful property, not a design constraint. The kernel API is Plan 9-heritage first. Compatibility is provided by translation layers (musl port, syscall shim, synthetic Linux-shaped 9P servers), not by designing the kernel around a foreign ABI.

When a Linux behavior conflicts with a Plan 9 behavior, Plan 9 wins internally; the compat layer translates. Examples:
- Internal signal model: Plan 9 notes (text messages). POSIX signals: translation in musl.
- Internal process model: `rfork` with flags. POSIX `fork`, `clone`, `pthread_create`: translated to `rfork(...)`.
- Internal multiplexed I/O: 9P pipelining + `rendezvous`. POSIX `poll` / `select` / `epoll`: translated to 9P-based wait/wake.

### 3.5 Userspace drivers, from day one

Kernel drivers are the exception, not the rule. The preferred — and from Phase 3 onward, the only — driver model is a userspace process that owns device memory and IRQs (via typed kernel handles) and exposes the device as a 9P server. The kernel provides the scaffolding (handle table, IRQ forwarding, VirtIO core for transport); the driver logic lives outside it.

Crashes are isolated. Updates don't require reboots. Auditing is tractable. The 9P interface is the public contract; the handle is the private mechanism.

This commitment is non-negotiable. The priming Phase 0 plan included an in-kernel virtio-blk for "Phase 3 expedience, promote to userspace by Phase 6." That deferral is rejected; Phase 3 ships userspace drivers from day one. The cost is that Phase 2 must produce a complete handle table and BURROW manager before Phase 3 begins. That cost is paid.

### 3.6 Maximum complexity, maximum verification

The kernel will not be small. By v1.0 it implements: territory management, EEVDF scheduler, virtual memory with NUMA-shape support, a 9P client with pipelining, handle table, BURROW manager, IRQ forwarding, `poll`, `futex`, signal delivery, PTY infrastructure, the entire compat shim. That is a real kernel — not minimalist for its own sake.

**Maximum complexity is permitted where it can be verified.** Every load-bearing invariant gets a TLA+ specification before the implementation is written. Fuzzers, sanitizers, and adversarial audit rounds are part of the development loop, not an afterthought. The audit pattern proven by Stratum (15 audit rounds, ~60 corruption-class fixes found, every round caught bugs the test suite missed) becomes Thylacine's permanent development cadence.

The trade is honest: Thylacine is not a minimalist OS. It is a **maximally rigorous** OS — the *interface* layer is simple (one mechanism: 9P), the *implementation* is no smaller than it has to be to do the job correctly, and the gap is closed by formal verification + adversarial audit + sanitizer-clean test matrices.

---

## 4. Target

### 4.1 Architecture

**Primary**: ARM64 (AArch64). No x86-64 at v1.0.

ARM64 is chosen because:
- Thylacine's primary development machine is Apple Silicon (M-series Mac).
- QEMU's `virt` machine on ARM64 runs under Hypervisor.framework with hardware virtualization — no instruction-level emulation, near-native performance during development.
- The ARM64 ISA is clean: no segmentation, no 40 years of compatibility barnacles, a coherent exception level model (EL0 user, EL1 kernel, EL2 hypervisor available, EL3 secure monitor available), and hardware security extensions (PAC, MTE, BTI) that matter for Thylacine's security posture.
- ARMv8.1+ Large System Extensions (LSE) atomics deliver lock-free primitives at hardware speed; LL/SC is the fallback for older hardware.
- x86's days as the primary platform are numbered. ARM64 dominates current development hardware and will dominate servers within Thylacine's v1.0 horizon.

x86-64 support is a v2.0 consideration. The abstractions built for ARM64 will be cleaner for having not been contaminated by x86 requirements, in the same sense that Stratum's design was cleaner for not having been ext4-compatible.

### 4.2 Development target

**Primary dev target**: QEMU `virt` machine, ARM64, on an Apple Silicon Mac, under Hypervisor.framework.

The `virt` machine gives:
- VirtIO block, network, GPU (virgl), input — clean, well-documented, designed for this purpose.
- GIC v2 or v3 interrupt controller (autodetected from DTB).
- PL011 UART for early-boot debug.
- ARM generic timer for tickless scheduling.
- PSCI for CPU on/off, reset, shutdown.
- VirtIO-GPU with virgl for hardware-accelerated rendering via the host GPU — Halcyon's framebuffer.

The gap between `virt` and Apple Silicon bare metal is real and deferred. Bare-metal Apple Silicon is a v2.0 goal (dependent on Asahi Linux's work for the AGX GPU and AIC interrupt controller).

### 4.3 First bare-metal target (RPi4/RPi5 — IN v1.0 scope as of 2026-06-15)

**Scope shift (2026-06-15, user-ratified): RPi4/RPi5 bare metal is now in v1.0
scope**, not the post-v1.0 sprint this section originally scoped. It is delivered
by the **Menagerie driver framework** (`docs/MENAGERIE.md`; ARCH §22.7; ROADMAP
§2.2) — a binding layer (discovery sources → the warden → a narrowed hardware
allowance → capability-sandboxed userspace driver Procs) into which the RPi driver
set drops, rather than a hand-coded board sprint. QEMU `virt` is a peer board in a
universal image (the DTB selects at boot), so the model proves out on `virt` with
zero real-hardware risk before the first RPi driver exists. The original "one
focused sprint after v1.0" framing below is superseded.

**Raspberry Pi 5.** Chosen because:
- GIC-400, PL011 UART, ARM generic timer all transfer directly from QEMU `virt` — no driver rewrite.
- VideoCore VII + mailbox: framebuffer via mailbox, same `/dev/fb/` 9P interface as VirtIO-GPU.
- Pi 5 + M.2 NVMe HAT: Stratum on real NVMe hardware.
- Network boot via TFTP: fast iteration loop without SD-card swapping.
- Public datasheets, open-source Linux drivers as reference.

Delta from QEMU `virt` to Pi 5 bare metal: EL2→EL1 drop sequence, RP1 mailbox setup, RP1 Ethernet driver. Estimated: one focused sprint after v1.0 stabilizes. See `ROADMAP.md §12.1`.

### 4.4 Scale targets

| Tier | Cores | RAM | Disk | Use |
|---|---|---|---|---|
| Minimum | 1 vCPU | 512 MiB | 1 GiB | Tests, CI |
| Typical dev | 4 vCPUs | 4 GiB | 64 GiB | Daily development VM |
| Production dev | 8 vCPUs | 16 GiB | 1 TiB | Heavy workloads inside VM |
| Stretch | 16 vCPUs | 64 GiB | 8 TiB | Validation only at v1.0 |

Single-machine OS. No distributed computing, no cluster management. 9P is network-capable; Thylacine itself does not manage a cluster.

### 4.5 Tail-latency budget (committed at v1.0)

Throughput-focused budgets are insufficient: a 50 ms commit pause is invisible as throughput loss but visible to any user expecting interactive latency. The committed v1.0 budget:

| Operation | p50 | p99 | p99.9 |
|---|---|---|---|
| Boot to UART banner | — | — | < 500 ms |
| Boot to login prompt | — | — | < 3 s |
| Syscall, no contention (e.g. `getpid`) | < 200 ns | < 500 ns | < 1 µs |
| Syscall, kernel-handled (e.g. `read`/`write` on pipe) | < 1 µs | < 5 µs | < 20 µs |
| Process creation (`rfork(RFPROC) + exec`) | < 200 µs | < 1 ms | < 5 ms |
| 9P round-trip (loopback Stratum) | < 50 µs | < 500 µs | < 2 ms |
| IRQ to userspace driver handler | < 1 µs | < 5 µs | < 20 µs |
| Halcyon frame time (60 Hz floor) | < 10 ms | < 16 ms | < 33 ms |

These are aggressive — seL4 / Fuchsia / Helios territory — and achievable on QEMU + Hypervisor.framework on Apple Silicon. They are gated:
- Boot times: Phase 8 v1.0 release exit. *(Measurement status, HOLOTYPE RW-11: not measurable as committed until a production boot configuration exists — the in-kernel test suite + joey's probe ladder run unconditionally in the only build shape; the kernel's own `boot-time:` self-measure reports ~1.25 s under HVF with the suite in-line, non-test fraction ~0.1 s. HT11.R4-F1/F2.)*
- Syscall latencies: Phase 8 v1.0 release exit. *(The original "measured continuously from Phase 2 onward" was never built — no per-syscall bench exists; the nearest measured proxy is loom-bench's NOP enter, 83 ns/op under HVF at RW-11. A getpid-class + pipe bench is owed. HT11.G2/G3.)*
- 9P round-trip: Phase 8 v1.0 release exit. *(The original "gated at Phase 4 exit" was never numerically gated; first measured at RW-11 — present-proxy full-path round-trip 24–61 µs under HVF, floor inside the 50 µs p50.)*
- Halcyon frame time: gated at Phase 8 exit.
- IRQ-to-handler: gated at Phase 8 v1.0 release exit (drives the userspace-driver argument; if we miss this number, the driver model is broken). *(Measurement status, RW-11: irq-bench as-built measures the test-mode slice-wait path, not the IRQ path — see `docs/reference/41-irq-bench.md` "What this bench actually measures"; the production wake paths are unmeasured. HT11.SA-1a/G4.)*

Tail-latency regression is treated as a bug, not a performance variance.

---

## 5. Properties, ranked

In order of priority when they conflict. Each property has a brief rationale; the conflict-tiebreak rule is the single most important output of this section.

1. **Correctness.** The kernel must not corrupt data, violate territory isolation, or permit privilege escalation. Correctness is non-negotiable. Every load-bearing invariant has a formal spec; every audit-trigger surface has an adversarial review.
2. **Security.** Territory isolation as the primary boundary (I-1); no superuser identity — privilege only via scoped, audited legate elevation (I-22). Stratum's cryptographic integrity as the storage boundary. Userspace drivers as the fault-isolation boundary, made safe by the SMMU/IOMMU (DMA isolation; v1.0 per IDENTITY-DESIGN.md §8). Hardware extensions PAC + BTI used everywhere they apply; KASLR, ASLR, W^X as baseline. (MTE → Phase 8 and CFI → post-v1.0 are deferred, reconciled 2026-05-28; see ARCHITECTURE §15.5.)
3. **Auditability.** The interface layer is simple — one mechanism: 9P. The implementation is no smaller than it must be to do the job correctly, but every component has a bounded specification and a documented interface. A reviewer should be able to read one component without depending on knowledge of the rest. (Renamed from "Simplicity" — the priming was honest about the kernel's scope; auditability is the property worth optimizing.)
4. **Usability.** Halcyon should be a genuinely pleasant environment. The graphical shell is not a compromise; for the workflows it covers, it should be better than a terminal emulator running inside a windowing system.
5. **Compatibility.** Linux/POSIX binary compatibility is useful. It is not load-bearing. Degraded compatibility is acceptable; degraded correctness or security is not. musl-static and musl-dynamic ARM64 binaries run; glibc binaries run on best-effort.
6. **Performance.** Fast enough not to be the bottleneck — see the latency budget in §4.5. Throughput is permitted to land at ~70-80% of bare metal; tail latency is not permitted to spike. Performance is enforced by budget, not optimized at the expense of higher-priority properties.

**Conflict-tiebreak rule**: when properties N and M conflict, N wins iff N is ranked higher. This is not flexible. A design proposal that improves performance at the cost of correctness is rejected. A design proposal that improves usability at the cost of compatibility is accepted.

---

## 6. Comparable systems

A non-exhaustive list of systems this project should be measured against. Detailed comparisons are in `COMPARISON.md`.

| System | What they did right | Where they fell short | Relevance |
|---|---|---|---|
| **Plan 9 from Bell Labs** | Territory model, 9P, "everything is a file" taken literally, factotum, Dev vtable | Did not survive the industry transition; graphics model (rio/8½) didn't fit the modern workflow; user-facing applications never reached critical mass | Direct ancestor; we inherit the model |
| **9Front** | Kept Plan 9 alive; better hardware support; SMP improvements; modern USB | Still Plan 9-shaped; no encryption story for storage; not aimed at being a "daily driver" | Reference implementation; many decisions cite 9Front |
| **Linux** | Hardware support, tooling, ecosystem, performance | Architectural sprawl; Unix semantics underneath all the modernization; capability model (capabilities, territories, cgroups) is bolt-on | Compat target; not an architectural model |
| **Fuchsia / Zircon** | Capability-based microkernel; typed handles; VMOs as first-class kernel objects; pipelined IPC | Closed development model; complex protocol surface; failed product strategy | Architectural source for typed handles + VMOs (subordinated to 9P) |
| **seL4** | Formally verified microkernel; capability-based; minimal TCB | Hostile ergonomics for application development; capability mediation everywhere is heavyweight | Verification model; the "specs come before code" methodology |
| **Redox** | Microkernel + Rust + 9P-ish scheme model | Limited driver coverage; small ecosystem; not yet daily-driver capable | Adjacent project; valuable lessons on Rust + microkernel trade-offs |
| **Helios (CMU)** | Per-core kernel instances + RPC channels (multikernel ancestor); influences pipelined 9P | Research-only; never aimed at a usable system | Architectural inspiration for v2.x multikernel direction |
| **Barrelfish** | Multikernel architecture; per-core state with explicit messages | Research-only; no production users | Multikernel design-direction reference |
| **MINIX 3** | Userspace drivers; reincarnation server | Slow (~8% L4 perf overhead); never reached daily-driver status | Userspace-driver reference; cautionary tale on IPC overhead |

The closest peer in spirit is **Plan 9 / 9Front**. The closest peer in technical substrate is **Fuchsia**. The closest peer in development methodology is **seL4** + **Stratum**. Thylacine combines all three.

---

## 7. Novel angles (preview)

Detailed in `NOVEL.md`. Each is a concrete, testable commitment.

| # | Angle | Risk | Sequence |
|---|---|---|---|
| 1 | 9P-as-universal-composition, total | Low | Foundational |
| 2 | Userspace drivers via typed handles + BURROW zero-copy | Medium | Phase 2-3 |
| 3 | Pipelined 9P client (out-of-order, flow-controlled) | Low | Phase 5 |
| 4 | Halcyon graphical scroll-buffer shell, no windowing system | Medium-high | Phase 8 (final) |
| 5 | POSIX surfaces as 9P servers (`/proc`, `/dev`, `/sys`, `/dev/pts`) | Low | Phase 5-6 |
| 6 | Stratum as native filesystem (Stratum v2 stable) | Low | Phase 5 |
| 7 | Per-process territory inheriting Stratum's per-connection territory | Low | Phase 5 |
| 8 | EEVDF scheduler with SOTA hardening (PAC, BTI, KASLR, ASLR, W^X, LSE atomics, stack canaries) from day one; MTE (Phase 8) + CFI (post-v1.0) deferred per ARCH §15.5 | Medium | Phase 1-2 |
| 9 | Formal-verification cadence: 17 TLA+ modules pinning the load-bearing invariants | Low-medium | Continuous |
| 10 | Designed-not-implemented v2.0 hooks: factotum capability mediation, multikernel SMP, in-kernel Stratum driver | Low | Phase 0 contracts; v2.0 implementations |

Total novel-angle implementation: ~50-70 KLOC of C99 (kernel) + ~20-30 KLOC of Rust (userspace drivers, Halcyon) + ~3-5 KLOC of TLA+. Within the ~100-130 KLOC budget for a complete v1.0.

---

## 8. Load-bearing invariants (first pass)

These are the invariants that, if violated, constitute correctness or security failure. Every one of these gets a TLA+ spec or equivalent formal treatment; every one is enumerated in `ARCHITECTURE.md §N` (the "Invariants that must hold" section). These are the audit-trigger anchors.

**Process and isolation invariants**:
- I-1. **Territory isolation**: territory operations in process A do not affect process B's territory, except via explicit shared-mount handoff at process creation.
- I-2. **Capability monotonicity**: a process's capability set can only be reduced (via `rfork`), never elevated, without kernel mediation.
- I-3. **Territory acyclicity**: mount points form a DAG, never a cycle.

**Handle and capability invariants**:
- I-4. **How a handle crosses**: only at birth, from parent to child, or by offer and claim on a connection both sides hold. No syscall places a handle in another process's table. 9P remains the only way to publish something. (Reworded 2026-12-22; it was "only via 9P sessions".)
- I-5. **Hardware-handle non-transferability**: `KObj_MMIO`, `KObj_IRQ`, `KObj_DMA` handles cannot be transferred — the transfer syscall has no code path for them. Enforced at the syscall site.
- I-6. **Right monotonicity**: handle rights can only be reduced when transferring, never elevated.
- I-7. **BURROW lifecycle**: a BURROW's pages remain live until the last handle is closed *and* the last mapping is unmapped. No reader-after-free at the kernel level.

**Concurrency invariants**:
- I-8. **Scheduler progress**: every runnable thread eventually runs (no starvation under EEVDF's deadline computation).
- I-9. **Wakeup atomicity**: no wakeup is lost between a thread's wait-condition check and its sleep.
- I-10. **9P tag uniqueness**: per session, no two outstanding requests share a tag.
- I-11. **9P fid uniqueness**: per session, fid identity is stable for the duration of its open lifetime.

**Memory invariants**:
- I-12. **W^X**: every page is writable or executable, never both, never transitionable without explicit syscall mediation.
- I-13. **Kernel-userspace isolation**: TTBR0 (user) and TTBR1 (kernel) page tables enforce that userspace cannot read or write kernel memory; speculation-attack mitigations (KPTI-equivalent if needed on relevant hardware) gate side channels.

**Cryptographic invariants** (delegated to Stratum but observed at the OS boundary):
- I-14. **Storage integrity**: every block read from Stratum is integrity-verified against the Merkle root before being returned to userspace.

**Boot and recovery invariants**:
- I-15. **DTB-driven discovery**: the kernel's hardware view derives entirely from the DTB; no compile-time hardware constants exist outside `arch/arm64/<platform>/`.
- I-16. **KASLR**: the kernel image base address is randomized at boot.

This list is the first pass. `ARCHITECTURE.md §N` enumerates the full set with file-level and spec-level traceability. Every entry maps to one or more TLA+ specs or runtime-checked assertions.

---

## 9. Non-goals

Explicit, with rationale. Each non-goal is a deliberate scope choice; relaxing a non-goal requires re-opening this section.

**Out by design**:

- **Overlapping, floating, z-ordered windowing.** *(Reworded 2026-09-01; the intent is unchanged, the letter had rotted.)* No floating windows, no z-order, no user-draggable free placement, no persistent app-owned overlays — that is the anti-window thesis (`docs/TAPESTRY.md` §14, `docs/HALCYON.md`). The display *is* composed — by `tapestryd`, a file server serving one 9P tree — so "everything is 9P, including the display" holds by construction rather than by absence: the non-goal was never "no display server," it was "no second composition mechanism alongside 9P," and tapestryd is not a second mechanism. If you need overlapping windows, Thylacine is not your OS.
- **Web browser, multi-pane IDE, Office-suite-class applications.** These applications are designed around overlapping windows, side-by-side panes, or document-style canvases. Halcyon's scroll-buffer model does not host them. Rationale: the OS targets shell-driven workflows; targeting GUI applications would invalidate the shell-as-UI thesis.
- **Audio at v1.0.** *Relaxed 2026-09-05 by operator direction; the **Nocturne** design (`docs/NOCTURNE.md`) was RATIFIED 2026-09-06 by operator vote and builds the audio system now.* The original rationale is kept as the bar rather than as the deferral: a half-baked audio stack is the kind of stub the project explicitly rejects, so audio ships properly or not at all — the Nocturne design (N-0, ratified §13) and its sequencing (N-1..N-7) are held to that. Whether Nocturne rides v1.0 or v1.1 is a ROADMAP call at ratification.
- **Bluetooth, USB peripherals beyond keyboard+mouse, hardware sensors, hardware acceleration beyond VirtIO-GPU.** v1.0 hardware: storage (VirtIO block / NVMe), network (VirtIO net / Ethernet), display (VirtIO GPU / framebuffer), input (VirtIO input / USB HID). Rationale: dev VM target; real-hardware breadth comes post-v1.0.
- **x86-64 support at v1.0.** ARM64 only. Rationale: clean abstractions; the cost of carrying x86 from day one outweighs the userbase win at v1.0 scale.
- **setuid binaries.** Plan 9 didn't have setuid; Thylacine doesn't either. Rationale: setuid is a security disaster; the post-v1.0 capability-elevation mechanism (factotum-mediated) is designed in `ARCHITECTURE.md §15` but not implemented at v1.0. v1.0 programs that need elevated privileges run as elevated users from process creation.
- **Distributed or clustered OS.** Single machine. 9P can be used over a network, but Thylacine itself does not manage a cluster. Rationale: scope; clustering is Ceph / Kubernetes territory.
- **Windows binary compatibility.** Not in scope, ever.
- **NUMA optimization at v1.0.** Single-socket only. Rationale: dev VM target; allocator is NUMA-shaped so v2.0 multi-socket is configuration, not rewrite.

**Deliberately out at v1.0, contracted in `ARCHITECTURE.md` for v2.0 implementation** (the "designed-but-not-implemented" pattern):

- **Capability elevation via factotum.** Designed in `ARCHITECTURE.md §15.4`. v1.0 has no elevation mechanism.
- **Multikernel SMP** (Barrelfish-style per-core kernel instances). Designed sketch in `ARCHITECTURE.md §20.6`. v1.0 is a single-kernel-with-per-CPU-data-discipline.
- **In-kernel Stratum driver** (bypass 9P client overhead for root FS). Designed in `ARCHITECTURE.md §14.4`. v1.0 mounts Stratum via the kernel's 9P client.
- **`epoll`, `inotify`, `io_uring` syscall surfaces.** `poll` and `select` are v1.0; the others land post-v1.0. Linux binaries that require them are best-effort at v1.0.
- **HW video decode.** Software decode at v1.0; HW decode via VirtIO video extension post-v1.0.
- **In-kernel Rust components.** The kernel is C99 at v1.0; selected modules (9P client, ELF loader, handle table) are candidates for Rust port at v2.0. Code is written so the port is mechanical.

---

## 10. Relationship to Plan 9 and 9Front

Thylacine is not a Plan 9 fork. It does not derive from Plan 9 source code. It is a new OS that takes Plan 9's ideas seriously and implements them in 2026, on current hardware, with current tools, current security understanding, and current verification methodology.

**Specifically inherited from Plan 9**:
- The territory model (per-process, composable via `bind`/`mount`).
- 9P (specifically 9P2000.L; see `ARCHITECTURE.md §11`) as the universal IPC and resource protocol.
- The `Dev` vtable pattern for kernel devices.
- `rfork` as the universal process/thread creation primitive.
- Notes as the internal asynchronous-message model (POSIX signals are a translation surface).
- The principle that authentication and key management are separate services (→ janus).
- The synthetic filesystem as the administration interface (→ `/ctl/`, `/proc/`).
- `Walkqid`, fid, qid, the open Spoor as the fundamental kernel currency.

**Specifically not inherited**:
- Plan 9's graphics model (rio / 8½). Halcyon replaces it entirely.
- Plan 9's C dialect (with `auto`, function nesting, `channel` keywords, etc.). Thylacine uses standard C99 in the kernel.
- Plan 9's network stack. Thylacine uses a modern TCP/IP stack (smoltcp-Rust port) exposed as a `netd` userspace 9P server serving `/net` (the Plan 9 idiom); the design lands in Phase 8 (ROADMAP §9.1 + the HOLOTYPE #68 net design pass).
- Plan 9's on-disk filesystem (cwfs, fossil, kfs). Stratum replaces it entirely.
- Plan 9's authentication protocol (p9any, p9sk1). Thylacine uses Stratum's PQ-hybrid wrap-key mechanism via janus; 9P-level authentication delegates to it.

**9Front is acknowledged as the most vital continuation of Plan 9 ideas**. Where 9Front has made good decisions (improved USB, better hardware support, SMP improvements, various protocol refinements), those decisions are studied and respected. Thylacine does not compete with 9Front — it asks a different question. 9Front asks "how does Plan 9 stay alive?". Thylacine asks "what would Plan 9 have become if the industry had not walked away?".

---

## 11. Relationship to Stratum

Stratum is Thylacine's native filesystem. This relationship is intentional and architectural:

- **Stratum v2 is feature-complete and shipping (as of 2026 Q2).** All nine phases of Stratum's v2 roadmap have landed: foundations, lock-free Bε-tree, persistence, integrity + crypto (ML-KEM-768 + XChaCha20-Poly1305 hybrid), multi-device + quorum, territories, cold tier, the comprehensive POSIX surface, and the 9P client interfaces. Integration is consumed via Stratum's three stable ABIs documented in `stratum/docs/OS-INTEGRATION.md` — Thylacine binds to the 9P2000.L wire surface (Stratum's recommended OS integration path).
- **Thylacine's Phase 5 integrates against Stratum v2's stable 9P interfaces.** The 9P2000.L dialect with Stratum extensions: `Tsync` (explicit sync barrier), `Treflink` (single-dataset reflink; cross-dataset gated on Stratum's rekeying primitive), `Tbind` / `Tunbind` (per-connection subvolume composition), `Txattrwalk` family (POSIX xattrs end-to-end). The 9P2000.L baseline (`Tlopen`, `Tlcreate`, `Tsymlink`, `Tmknod`, `Trename`, `Treaddir`, `Tstatfs`, `Tgetattr`, `Tsetattr`, `Treadlink`, `Tlock`, `Tgetlock`, `Tlink`, `Tmkdir`, `Trenameat`, `Tunlinkat`) provides every modern POSIX primitive Thylacine's syscall layer needs. Thylacine's kernel 9P client (Phase 5) speaks the wire dialect directly; the syscall layer translates Thylacine native calls into 9P messages.
- **The deployment model**: `stratumd` is a userspace daemon, one process per pool, bound to a Unix socket. It exposes both an FS surface (the user-facing filesystem) and a separate `/ctl/` surface (the admin synthetic 9P FS — pools, datasets, snapshots, scrub, events, Prometheus metrics). Thylacine's kernel 9P client mounts the FS surface at `/`; userspace tools dial the `/ctl/` socket directly (typically through a `/srv/stratum-ctl/` mount).
- **The `.key` sidecar discipline is non-negotiable.** Stratum is post-quantum encrypted by default — there is no plaintext mode. The wrapped key lives separate from the pool block device (the separability IS the security boundary). Thylacine's boot path must unwrap the key (passphrase / TPM / hardware token / Argon2id-from-typed-input) before invoking `stratumd`; the unwrapped key is `mlock`ed + `MADV_DONTDUMP`'d and consumed by `stratumd` once at mount. See `stratum/docs/OS-INTEGRATION.md §5` for the canonical key-delivery options.
- **Stratum's per-connection territory model maps directly to Thylacine's per-process territory model.** Each Thylacine process establishes its own 9P connection to Stratum at process creation; each connection gets its own Stratum-side territory; the per-process Thylacine territory and the per-connection Stratum territory are complementary layers. The Thylacine territory governs cross-server composition (e.g. mounting Stratum + a network FS + `/dev/`); the Stratum per-connection territory governs composition *within* a single Stratum connection (e.g. multiple subvolumes overlaid via `Tbind`). A program that wants `home/` from one Stratum subvolume and `code/` from another can do it either way: two `mount()` syscalls (Thylacine-level), or one mount + two `Tbind` ops (Stratum-level). Both work; the first is simpler, the second more efficient.
- **Stratum's `janus` key agent is a userspace 9P server** — exactly the driver model Thylacine uses for everything. It runs unchanged on Thylacine. Authentication backends (passphrase, TPM 2.0, YubiKey, PKCS#11) all transfer; janus on Thylacine is the same binary as janus on Linux/macOS.
- **POSIX surface delivered by Stratum** (Thylacine consumes via 9P; no per-feature work needed unless the kernel mediates): inodes + dirents + xattrs + file seals (`F_SEAL_*`) + advisory locks (`flock` / OFD locks) + `statx` + `name_to_handle_at` / `open_by_handle_at` + `copy_file_range` (whole-file MVP) + `reflink` (single-dataset) + `rename` family (`RENAME_EXCHANGE` / `_WHITEOUT` / `_NOREPLACE`) + `fallocate` (PUNCH/COLLAPSE/INSERT/ZERO/UNSHARE) + symlinks + hard links + `O_TMPFILE` + `posix_fadvise` + inline-data optimization (≤100 B). Deferred upstream (Thylacine accommodates as Stratum lands): cross-dataset reflink, `inotify`/`fanotify`, FS-verity API, `O_DIRECT`, quotas. None of these are v1.0 blockers per Phase 6 (Linux compat) policy.
- **Stratum's formal verification posture** (TLA+ specs, adversarial audit loop, property-based tests, fuzz harness) is the model for Thylacine's own correctness work. The audit pattern, the spec naming convention, the buggy-config counterexample pattern — all transfer. Stratum has TLA+ specs for sync (3-phase), nonce machinery, allocator, tree commit, territory, inode, dirent, xattr, snapshot, quorum, and others; Thylacine ships **17 TLA+ modules** pinning the §28 load-bearing invariants (the authoritative inventory is `ARCHITECTURE.md §25.2`: scheduler/territory/handles/burrow/9p_client/poll/pipe/tsleep/corvus + the sched_ctxsw/sched_oncpu/sched_alpha/asid/death_wake redesign models + the loom/loom_multishot/loom_order family). The three originally-planned `futex`/`notes`/`pty` specs were dropped 2026-05-23 (torpor + notes are prose-validated; PTY is unbuilt); spec-first design is now applied per-surface (the broad spec-to-code suspension, re-enabled for the SMP/ASID/death-wake/Loom surfaces).

Stratum was not designed for Thylacine. It fits as if it was. The fit is evidence that both projects are built on the same proposition: 9P as the universal composition mechanism.

**Stratum/Thylacine coordination at Phase 5 (the integration phase)**:

Thylacine Phase 5 entry consumes Stratum v2's stable 9P2000.L wire + libstratum-9p (optionally) + 9P-served `/ctl/` admin surface. Phase 5 chunks are no longer gated on Stratum-side delivery — Stratum is ready. The Phase 5 plan is bounded by Thylacine's own deliverables: kernel 9P client (with `specs/9p_client.tla` written first per CLAUDE.md spec-first policy), mount path integration, `.key` sidecar handling, `stratumd` lifecycle inside Thylacine's userspace-driver-as-9P-server pattern, and `/ctl/` consumption.

The encryption / snapshot / MVCC / multi-device / dedup / cold-tier features of Stratum are Thylacine-transparent — the kernel sees only the 9P interface. None of those features gate Thylacine's progress. Only the 9P client correctness, mount integration, and key handling matter for Thylacine-side integration.

---

## 12. Relationship to Linux and POSIX

Thylacine is not a Linux clone. It is an OS that *runs* a useful subset of Linux software via translation, where translation can be done without compromising the kernel's design.

**Tier 1 — native**: programs compiled for Thylacine against **pouch** — the Thylacine-native POSIX libc (a musl derivative; binding design `POUCH-DESIGN.md`, execution Phase 6). Build clean, link clean, run with full functionality. Target: BusyBox coreutils, bash, rc, gcc/clang, vim, ssh, curl, Python, the entire Plan 9 userland (rc, troff, mk, etc.).

**Tier 2 — static Linux ARM64 binary**: pre-built static ARM64 ELF binaries that use a top-50 Linux syscall surface. Run via the kernel's syscall translation shim. Best-effort; works for most CLI tools.

**Tier 3 — Linux container**: OCI container images run inside a Thylacine territory. The kernel primitive (territory) handles container isolation; synthetic Linux-shaped 9P servers (`/proc`, `/sys`, `/dev` Linux layout) provide the expected files. This is the "flatpak / Steam Deck" model — containers as territories, not as a separate kernel subsystem.

**Out of scope at v1.0**: glibc-dynamic binaries (no `/lib/aarch64-linux-gnu/ld-linux-aarch64.so.1`); programs that require `epoll` / `inotify` / `io_uring` (those land post-v1.0); programs that require non-trivial `/sys` parsing.

The compat layer is *additive*: it does not modify the kernel API. The kernel API is Thylacine-native; compat is a userspace library + a thin syscall shim. Removing the compat layer leaves a working OS.

Tier 1 — **pouch** — is the load-bearing tier. Thylacine's practicality as a real OS depends on the reuse of well-written POSIX/Linux/BSD software, and pouch is that path: it carries the entire burden of POSIX translation in userspace so the kernel carries none of it (invariant P-1 — no foreign syscall number ever enters the kernel). pouch is a first-class Thylacine component, not a grudging compat shim — contrast Plan 9's second-class APE. Its execution phase (Phase 6) deliberately preempts the close of Phase 5; binding design in `POUCH-DESIGN.md`.

---

## 13. Utopia — the textual POSIX milestone

Before Halcyon arrives — Halcyon is deliberately the *last* phase of v1.0 (Phase 8), per `ROADMAP.md` — Thylacine has a named milestone: **Utopia** — the textual POSIX environment that proves the kernel + 9P client + Stratum + compat layer all compose into something a developer could actually use, even without graphics. Utopia is the project's first user-facing deliverable; it lands at Phase 5 exit and is the v0.5-equivalent. Polished Utopia + Linux compat + network + hardening + audit (Phases 5-7) is the **practical working OS** that v1.0 commits to; Halcyon (Phase 8) is the graphical layer added on top of an already-stable, already-shippable substrate.

The test for Utopia is *"does it feel real, not broken?"* — a developer SSHing into a Thylacine VM (or attaching via the QEMU UART console) should be able to:

- Run a shell — both `rc` (Plan 9 native, scriptable) and `bash` (POSIX compat for Linux scripts).
- Run a complete coreutils suite — every standard CLI tool a Linux developer reaches for, with Linux-compatible flag semantics, not a stripped-down subset.
- Compile and run C programs against the musl port.
- Use `vim`, `less`, `top`, `htop`, `tmux`, `ssh`, `git`, `make`, `curl`, `python3`, `gcc`/`clang` — all the textual tools that depend on `termios`, `poll`, `pty`, signal handling, and threading working correctly.
- Run pipelines with redirection, job control (`Ctrl-Z` / `bg` / `fg`), and `Ctrl-C` interruption that translates correctly to Plan 9 notes underneath.
- Open files on Stratum and trust that crash safety + integrity verification work.
- Run a static Linux ARM64 binary via the syscall translation shim.

### 13.1 The userland layering

Three userland tiers ship with Utopia, layered by audience and breadth:

**Tier 1 — Plan 9 userland (native, ports)**:
- `rc` — Plan 9's shell. The native scripting environment. ports `rc-9front`.
- `mk` — Plan 9's `make` replacement. Cleaner semantics, simpler grammar.
- `awk`, `troff`, `tbl`, `eqn` — Plan 9 ports.
- `9` — the launcher for Plan 9 commands when invoked from `bash` context.
- Source: `9base` / `plan9port` ports adapted to musl.

**Tier 2 — Modern coreutils (POSIX-compatible default)**:
- A complete GNU-coreutils-equivalent suite providing every flag and option a Linux developer expects. Sourced as a port of one of:
  - **GNU coreutils** (the reference; widest compatibility; large; GPL).
  - **uutils-coreutils** (Rust rewrite of GNU; modern memory-safe; permissive license; reaching parity).
  - **sbase + ubase** (suckless; minimal; smaller surface; missing some Linux extensions).
- The decision (Phase 5 entry) is between GNU coreutils and uutils-coreutils. Default lean: **uutils-coreutils** (Rust rewrite) — under the SOTA-from-start tenet, a memory-safe modern implementation beats the C reference. GNU coreutils is the fallback if uutils has functional gaps Phase 5 surfaces.
- Coverage: `ls`, `cat`, `echo`, `cp`, `mv`, `rm`, `mkdir`, `rmdir`, `chmod`, `chown`, `chgrp`, `ln`, `touch`, `stat`, `du`, `df`, `tee`, `dd`, `seq`, `yes`, `true`, `false`, `test`, `[`, `expr`, `printf`, `printenv`, `env`, `pwd`, `which`, `whoami`, `id`, `groups`, `hostname`, `uname`, `date`, `tty`, `tput`, `clear`, `reset`, `sleep`, `timeout`, `nice`, `nohup`, `time`, `kill`, `pkill`, `pgrep`, `ps`, `top`, `htop`, `free`, `vmstat`, `lsof`, `tar`, `gzip`, `bzip2`, `xz`, `zstd`, `cpio`, `find`, `xargs`, `sort`, `uniq`, `wc`, `head`, `tail`, `cut`, `paste`, `join`, `split`, `csplit`, `comm`, `diff`, `patch`, `cmp`, `md5sum`, `sha256sum`, `b3sum`, `od`, `hexdump`, `xxd`, `strings`, `file`, `grep`, `sed`, `awk`, `tr`, `fmt`, `fold`, `pr`, `nl`, `column`, `expand`, `unexpand`, `iconv`, `base64`, `base32`, `b2sum`, `realpath`, `readlink`, `dirname`, `basename`, `mktemp`, `install`, `getopt`, `getopts`, `mountpoint`, `chroot`, `runuser`, `sudo` (translates to janus-mediated capability requests; v1.0 stub).

  This is the full standard Linux-developer expectation. **No subset.** A Utopia where `cp -a` doesn't preserve xattrs because we shipped a stripped coreutils is a broken Utopia.

**Tier 3 — POSIX BusyBox (recovery / minimum-viable)**:
- BusyBox compiled against musl, included in the initramfs and as a single-binary recovery option. The Tier 2 coreutils are the everyday tools; BusyBox is the "kernel boots, modular coreutils failed to mount, here is everything you need in one binary" recovery surface.
- This dual presence (Tier 2 for daily use, BusyBox in initramfs) is the standard for hardened Linux distributions; Thylacine adopts it.

The same Stratum that holds `/usr/bin/` holds `/sbin/busybox`; both are accessible regardless of mount state.

The Utopia milestone exists because Halcyon is too risky to be the first user-facing thing. If Halcyon's scroll-buffer-with-inline-graphics model has surprising edge cases (and it will), the project must already be in a position where someone can use Thylacine for real work without it. Utopia is that position.

The minimum-viable Utopia surface is enumerated in `ARCHITECTURE.md §23.2`:

- **Native + compat shells**: `rc`, `bash`.
- **musl libc port** with full Thylacine syscall support.
- **`poll`, `select`** — without these, every interactive program is broken.
- **`futex`** — every threaded program needs this.
- **`/proc` synthetic 9P server** with Linux-compat field names.
- **`/dev/{null,zero,random,urandom,tty}`**.
- **`/dev/pts/`** — pseudo-terminals for `ssh`, `tmux`, `vim`.
- **`termios` on `/dev/cons`** — raw mode, cooked mode, echo control.
- **Signal translation** — every POSIX signal that doesn't directly conflict with Plan 9 notes.
- **TPIDR_EL0 save/restore** for TLS.
- **`/etc/{passwd,group,hostname,resolv.conf,localtime}`** as ordinary Stratum files.
- **`/tmp`, `/run`** as tmpfs.
- **Dynamic linker** (`ld-thylacine.so` — musl's, relinked) — **confined to this Linux-binary-compat tier, sandboxed Fuchsia-style (libraries supplied as capabilities, no ambient `LD_*` search; full-RELRO + BIND_NOW + PIE).** Native Thylacine userspace is **statically linked**, and dynamic linking is **refused for native programs — a permanent conviction** (REVENANT / `docs/EXEC-LOAD-DESIGN.md` §7): Stratum's content-addressing already dissolves the disk argument, the only surviving RAM argument is small, and the sole mechanism that would capture it without a linker is KSM — an ASLR-defeating dedup side channel (CVE-2015-2877, *Dedup Est Machina*) that a hardening-first OS must not adopt. This compat tier is the *sole* home for a dynamic linker, inside the explicitly-degraded foreign-binary blast radius.

Once Utopia ships at Phase 5 exit, the substrate is already *useful*. Linux compat (Phase 6) and hardening (Phase 7) extend the practical working OS while Halcyon's design risk is held at arm's length. Halcyon (Phase 8) inherits a hardened, audited, network-capable, Linux-binary-compatible substrate. Halcyon adds graphics; everything else proves the rest works first.

Utopia is not a separate codebase or build target — it is the state of the system at Phase 5 exit. The name marks the milestone, not the artifact. When this document refers to Utopia, it means the v0.5 POSIX-textual-environment-on-9P-substrate; when it refers to Halcyon, it means the v1.0 graphical-scroll-buffer-shell that lands at Phase 8. **If Halcyon's medium-high risk materializes and Phase 8 slips, the project ships the textual v1.0-rc produced at Phase 7 exit as v1.0 and treats Halcyon as v1.1.** This sequencing is deliberate insurance against the riskiest novel angle.

---

## 14. Halcyon — the graphical shell

> **SUPERSEDED as the operative model (kept as the Phase-0 record).** This
> section is the original vision: the scroll buffer as the *sole* primitive,
> written before the compositor architecture (2026-06-08, TAPESTRY §13-18), the
> two-environments statement (2026-06-15, AURORA.md), and the Halcyon kickoff
> (2026-09-01 — the Genera rich-text layer, Beacon, Vulkan rendering). The
> authoritative model is **`docs/HALCYON.md`**; the scroll-buffer insight
> survives inside it as the shell pane's transcript. Read on for the record,
> not for the plan.

Halcyon deserves its own section in the vision document because it is the most unusual design decision and the most exposed to "this can't work" objections.

The premise: a shell that is also the graphical environment. Not a terminal emulator inside a window manager — the shell itself renders images, plays video, and displays rich output, with the scroll buffer as the display surface.

### 13.1 The scroll-buffer model

The output stream is a sequence of entries. Each entry is either:
- A **text region**: rendered in the current font with standard terminal semantics (cursor position, color attributes, line wrapping).
- A **graphical region**: a fixed-dimension pixel buffer, rendered inline, scrolling naturally with the text stream.

When an image is displayed, it occupies N lines of the scroll buffer as a rendered bitmap. When output scrolls, the image scrolls with it. History is preserved. The model is simple enough to implement correctly, simple enough to formally specify the layout state machine, and rich enough to replace a windowing system for daily work.

A rough sketch of what a Halcyon session looks like:

```
$ ls
src/  docs/  Cargo.toml  README.md
$ display thylacine.png
[image: 1024×768 PNG, occupies 30 lines of scroll buffer]
$ play recording.mp4
[video: 720×480, plays inline, scrolls if more output appears]
$ cat src/main.rs | grep fn
fn main() { ... }
fn parse_args() { ... }
$
```

### 13.2 Video via synthetic filesystem

Video playback is not a Halcyon built-in. It is a 9P server:

```
/dev/video/player/
    ctl          ← write: "play <file>", "pause", "seek <seconds>", "stop"
    position     ← read: current position in seconds
    duration     ← read: total duration
    frame        ← read: current decoded frame (BURROW handle, ARGB32)
    audio/ctl    ← write: "volume <0..100>", "mute", "unmute"
```

Halcyon mounts the video server, polls `frame` (which is a BURROW handle for zero-copy access), and blits the result into a graphical region in the scroll buffer. Hardware video decoding (post-v1.0) is a driver that exposes this same interface. The shell does not need to know about codecs.

### 13.3 What Halcyon is not

- Not a Wayland compositor.
- Not an X11 server.
- Not Rio or 8½.
- Not a terminal emulator running inside anything else.
- Not capable of side-by-side editing, multi-pane layouts, or overlapping windows.

These are explicit non-features. If you need them, Thylacine is not your OS.

### 13.4 Implementation

Halcyon is written in Rust. It depends on:
- The Thylacine kernel's framebuffer device (a 9P server, userspace driver).
- A font rendering library (fontdue or equivalent — no FreeType dependency).
- A shell parser (custom; bash-subset compatible for interactive use; rc available as the scriptable alternative).
- The 9P client library for mounting servers.

Rust is chosen because Halcyon parses bash-subset syntax, manages a scroll buffer with mixed text/graphics regions, decodes images (PNG via the `png` crate), and renders fonts — these are exactly the domains where C's lack of bounds checking and string handling has historically produced UAF + buffer overflow CVEs (cf. bash CVEs over the years). The borrow checker eliminates a class of bugs that Halcyon's 9P-server boundary would otherwise need to defend against.

---

## 15. Open questions

Tracked here, resolved in `ARCHITECTURE.md` or carried into Phase 1+:

- **Q1**. EEVDF lookahead bound: what's the right service-time horizon? (Implementation decision in Phase 2; spec'd in `specs/scheduler.tla`.)
- **Q2**. Should Halcyon support transient pop-up regions for password prompts and confirmation dialogs? (Tentatively no — the password prompt is just a line of text reading from `janus`; confirmation is a `[Y/n]` prompt. If we ever need a pop-up, we've drifted into windowing-system territory.)
- **Q3**. v1.0 maximum core count. Tentatively 8; could push to 16 with extra Phase 8 testing. (Decision at Phase 8 entry.)
- **Q4**. Userspace TCP/IP: smoltcp Rust port vs. Plan 9 IP stack port to Rust. (Phase 7 decision; smoltcp is the default unless its memory profile or RFC-completeness is inadequate.)
- **Q5**. Video player codec coverage at v1.0. H.264 software decode is the baseline. AV1, HEVC, VP9 deferred to post-v1.0 unless one comes essentially for free via a FFI binding.
- **Q6**. Stratum extension propagation timing: when do new Stratum 9P extensions (post Phase 9) reach Thylacine's 9P client? Tentatively each Stratum extension that reaches Stratum's stable surface is added to Thylacine's client within a kernel patch release. The 9P client is designed to negotiate features at session establishment.

---

## 16. Revision history

| Date | Change | Reason |
|---|---|---|
| 2026-05-04 | Initial draft (Phase 0). | Ground-up rewrite from `tlcprimer/VISION.md` after Phase 0 challenge round. C99 kernel confirmed; userspace drivers from Phase 3; SOTA hardening (KASLR/ASLR/W^X/CFI/PAC/MTE/LSE) committed; tail-latency budget tightened; per-process 9P-connection model committed; designed-not-implemented pattern adopted for v2.0 contracts. |

---

## 17. Summary

Thylacine OS is the operating system Plan 9 would have become if the industry had not walked away. It is built from first principles, in the right language for each layer (C99 kernel, Rust userspace), for the right architecture (ARM64 first), with the right filesystem underneath it (Stratum), with the right shell as the face of it (Halcyon), and with maximum verification rigor at every level — formal specs, adversarial audits, sanitizer matrices, no shortcut implementations.

It is ambitious. The ambition is bounded, sequenced, and verified.

The thylacine was real. So is this.

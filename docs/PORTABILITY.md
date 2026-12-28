# PORTABILITY.md — the bare-metal portability arc ("Lazarus")

**Status: binding design -- SIGNED OFF + SEQUENCED 2026-06-05; atomics approach
amended 2026-06-06.** The section-9 forks are resolved (name "Lazarus" kept;
PAC/BTI/LSE -> runtime-conditional approved, incl. the boot-banner ABI; M1 =
W1 + W1.5 + W2 + W3 as a pre-Utopia arc, W4 post-v1.0). The **2026-06-06
amendment** (user-voted): W1 ships the inline LL/SC v8.0 floor (not
`-moutline-atomics` -- no kernel uses outline-atomics in-kernel) and a new
**W1.5** builds the Linux-style boot-time LSE alternatives-patcher to restore LSE
on capable cores at zero runtime cost (§4 + §4.5 + §9). M1 is the **first of two
pre-Utopia arcs** (Lazarus M1, then Loom) that land before Phase 7 (Utopia)
resumes at U-6d-b; per-workstream impl detail is authored at implementation time.
Authored 2026-05-30 after the HW-accel assessment mini-detour (see
`tools/run-vm.sh` commit `52d5663` for the empirical HVF findings).

**Working name: "Lazarus"** — the Lazarus-species motif (an extinct taxon
rediscovered alive; CLAUDE.md's naming sources). The thylacine leaves the
enclosure (QEMU emulation) for the wild (real silicon). *Held for signoff; rename
freely.*

---

## 1. Mission

Today Thylacine runs on exactly one substrate: QEMU `virt` under TCG emulation.
This arc makes the **same kernel binary** run on three:

1. **QEMU `virt` / TCG** — the current deterministic CI baseline. Unchanged.
2. **QEMU `virt` / HVF on Apple Silicon** — a near-native dev loop (the
   motivation: TCG boots take 16-26 s; HVF is the fast iteration win).
3. **Bare-metal ARM64 hardware** — first board **Raspberry Pi 400** (the
   lineage conviction that a real OS runs on real hardware).

**Method:** target the **ARMv8.0-A ISA floor** — the strict common subset of
Cortex-A72 (Pi 400), Cortex-A76 (Pi 5), and Apple M-series — and **light up
later features at runtime when the CPU implements them**. One binary, every
target, **no hardening loss on capable hardware**.

This arc was always partly committed: `ARCHITECTURE.md §4.4` names a first
bare-metal target and `§22` specs the `arch/arm64/<platform>/` structure (which
does not exist yet). Lazarus pulls that forward, makes it concrete, reconciles
the board choice, and adds the ISA-floor + GICv2 + software-RNG specifics the
assessment surfaced.

---

## 2. Why it is not "just RNDR" (the assessment, in one paragraph)

The hypothesis going in was "the only thing blocking acceleration is the RNDR
hard dependency." Ground truth (empirical, QEMU 10.0.2 + Apple Silicon)
falsified it. `kernel/random.c` is already graceful — RNDR absent means reads
return `-1` and **boot continues** (KASLR + the stack canary seed from the DTB
`rng-seed`/`cntpct`). Under HVF the kernel boots **natively** — LSE and PAC
execute fine, so the ISA was never the blocker — through almost all of GICv3
init. It dies in the GIC, two blockers: (1) a timing-sensitive `ESR.ISV=0`
data-abort syndrome on rapid back-to-back GICD MMIO that QEMU's HVF can't
emulate (a heisenbug — intervening MMIO hides it); and (2) the wall — the GICv3
**CPU-interface system registers** (`ICC_SRE_EL1` / `ICC_*`) are **undefined on
Apple cores** under HVF, because Apple Silicon uses AIC, not GICv3. Both are
solved by a **GICv2** path (MMIO CPU interface, no `ICC_*` sysregs) — which is
**also** what RPi 400 needs (BCM2711 = GIC-400 = GICv2). GICv2 is the convergent
investment.

---

## 3. Target matrix

| Target | CPU | ISA | LSE | PAC/BTI | RNDR | GIC | Accel | Role |
|---|---|---|---|---|---|---|---|---|
| QEMU virt (TCG) | `-cpu max` | v8.5+ | yes | yes | yes (emul) | v3 | tcg | CI baseline; deterministic; unchanged |
| QEMU virt (HVF) | Apple M-series | v8.6-ish | yes | yes | **no** | **v2** | hvf | the fast dev loop |
| RPi 400 | Cortex-A72 | **v8.0** | **no** | **no** | **no** | **v2** (GIC-400) | native | first bare-metal board |
| RPi 5 (secondary) | Cortex-A76 | v8.2 | yes | no | no | v2 (GIC-400) | native | covered by the v8.0 base |

The **v8.0 floor** is the binding compile target: it is the only baseline that
runs on every row. CI stays on `-cpu max` + GICv3 (full feature exercise,
deterministic); HVF + bare metal use GICv2.

---

## 4. W1 — ISA retarget to the v8.0 floor + the hardening-posture change

**Toolchain** (`cmake/Toolchain-aarch64-thylacine.cmake`):
- `-march=armv8-a` (drop `+lse+pauth+bti`), **keep** `-mno-outline-atomics`.
  Without `+lse` and with outline-atomics off, the compiler inlines **LL/SC**
  (`ldaxr`/`stlxr`) for every C11 `__atomic_*` op — which runs on every v8.0+
  core (A72 included). **LSE is the only true `#UD` wall on A72**; everything
  else degrades to NOPs.
  - **Why LL/SC inline and NOT `-moutline-atomics`** (this corrects the original
    flag wording; user-voted 2026-06-06 after the kernel-idiom research):
    outline-atomics turns every atomic into a `__aarch64_*` **function call**
    that runtime-branches on a `__aarch64_have_lse_atomics` global. That is a
    *userspace* portability technique (glibc / distro binaries that must run on
    any ARMv8 part) — **no serious kernel uses it in-kernel.** The Linux ARM64
    kernel explicitly passes `-mno-outline-atomics` and does its own boot-time
    LSE patching instead (Thylacine already matched Linux here). A kernel that
    detects its CPU at boot should not pay a call+branch on every atomic hot
    path. So the floor is plain inline LL/SC; LSE is restored — with **zero**
    steady-state runtime branch — by the **W1.5** boot-time patcher (§4.5).
- **Keep** `-mbranch-protection=pac-ret+bti`. PAC (`paciasp`/`autiasp`) and BTI
  markers are **HINT-space** (they do not need the `+pauth`/`+bti` arch
  extensions to emit): NOP on v8.0 (A72), **active** on v8.3/v8.5+ (M2; PAC
  only under HVF: measured 2026-11-10, HVF on the M2 reports `ID_AA64PFR1_EL1 = 0`,
  so a guest there has no BTI and the banner reads `features: PAC,LSE,CRC32`). So one
  binary gets full PAC/BTI on capable hardware and harmless NOPs on A72 — **no
  hardening loss on the M2 dev/accel platform.**

**Runtime gating** (the v8.3/v8.5 sysregs that *do* trap on A72):
- The `APIAKey*` MSR programming + `SCTLR_EL1.{EnIA,EnIB,EnDA,EnDB}` → gate on
  `FEAT_PAuth` (`ID_AA64ISAR1_EL1`). `arch/arm64/start.S` (§ start.S:446-461;
  the `SCTLR.EnIA/BT0` writes are already RES0-safe per the author's comment,
  but the `APIAKey` MSRs are undefined on A72 and MUST be gated).
- `SCTLR_EL1.BT0` → gate on `FEAT_BTI` (cleanliness; already RES0-safe).
- `kernel/test/test_hardening.c` → soften the `TEST_ASSERT(pac)`/`TEST_ASSERT(bti)`
  and the `SCTLR.EnIA`/`BT0` asserts from "must be present" to "enabled iff the
  CPU implements it" (the `TEST_EXPECT_EQ`-vs-ID-register consistency checks stay).

**Hardening posture change (ARCH §28 + TOOLING §10 banner — signoff-bearing):**
P1-H currently reads "MMU+W^X+extinction+KASLR+vectors+IRQ+canaries+PAC+BTI+LSE
(required)." Under Lazarus, **PAC / BTI / LSE become runtime-conditional**
(best-effort: active on capable hardware, absent on A72 because the hardware
lacks them). **W^X (I-12), KASLR (I-16), vectors, IRQ-safety, stack canaries,
extinction stay unconditional on every target.** The boot banner already prints
a runtime-detected `features:` line; the static hardening line is reworded to
reflect "conditional where the CPU permits." The honest security delta: on A72,
the PAC/BTI exploit mitigations are unavailable — that is a property of that
silicon, not a regression on M2/QEMU. Documented, not hidden.

Scope: bounded (toolchain + start.S gating + one test file + the banner string +
the doc reconciliations). W1 is **independently sound** — the LL/SC floor runs on
every v8.0+ target with no further work — and lands before W1.5.

**Scope caveat — W1 is the KERNEL only.** "Toolchain" above names exactly one
file, the kernel's. The userspace / pouch toolchains kept `+lse` and were still
emitting ARMv8.1 atomics long after W1 shipped — which §3 ("the v8.0 floor is the
binding compile target") does not permit, and which #71 surfaced as a `snare:ill`
on A72 — 893 unguarded LSE instructions across 101 binaries. That gap and its fix
are **§4.6 (W1u)**.

---

## 4.5 W1.5 — boot-time LSE alternatives-patching (restore LSE, zero runtime cost)

> **Implemented.** As-built: `docs/lazarus-status.md` (the W1.5 row) +
> `docs/reference/12-hardening.md` (the atomics-patching section). A few
> hundred patch sites (`g_alt_total`); `arch/arm64/alternatives.{c,h}` +
> `arch/arm64/atomic_lse.h` +
> `mmu_patch_text`. The deferred-detail choices below were resolved as: the
> scratch map is a single reserved vmalloc L3 slot (no per-patch allocation);
> the table is C-struct `alt_instr` (12 B, packed) with PC-relative offsets;
> `at s1e1r`+PAR_EL1 gives the site VA->PA. Audit-trigger rows landed
> (ARCH §25.4 + CLAUDE.md).

W1's floor inlines LL/SC for every atomic, which costs LSE-capable cores (M2,
A76, Pi 5) their faster single-instruction atomics. W1.5 restores LSE **with no
steady-state runtime branch and no function call** — the Linux ARM64 model:
compile the LL/SC baseline, then **rewrite the atomic sites to single LSE
instructions at boot** on cores that implement FEAT_LSE. One binary; A72 keeps
LL/SC; capable cores run native LSE; after the boot pass the code is exactly as
if compiled for that CPU.

**What gets patched.** Only the read-modify-write atomics benefit: `exchange`,
`compare_exchange`, `fetch_{add,sub,and,or,xor}` (u32 + u64) — each is an LL/SC
*loop* on v8.0 and a single `swp`/`cas`/`ldadd`/`ldclr`/`ldeor`/`ldset` on LSE.
Plain `load`/`store` are already single `ldar`/`stlr` on v8.0 and are left as
compiler builtins (no LSE benefit, nothing to patch). The RMW primitives are
re-authored (a small `arch/arm64/atomic_lse.h`) as an LL/SC default with the LSE
form recorded in an `.altinstructions`-style table; the spinlock + refcounts +
scheduler RMW sites route through them.

**The framework.** A Thylacine "alternatives" section + a boot-time patcher
(`arch/arm64/alternatives.{c,S}`). Each table entry records (orig_site,
lse_replacement, orig_len, alt_len, feature = FEAT_LSE). The patcher iterates the
table; for each entry, **iff `g_hw_features.atomic`**, it copies the single LSE
instruction over the LL/SC site and NOP-pads the tail to `orig_len` (the LL/SC
sequence is the longer of the two, so the replacement always fits). On an A72
(`!g_hw_features.atomic`) the pass is a no-op and every site stays LL/SC.

**Ordering.** The pass runs in `boot_main` after `hw_features_detect()` and after
the VM allocator is up (it maps a scratch page), and **before `smp_init()`**.
That makes it single-CPU: no other core can be executing a patched site while it
is being rewritten, and secondaries start later with cold I-caches, so they fetch
the already-patched bytes. The primary may have executed the LL/SC form before
the pass and the LSE form after — both are correct on an LSE-capable primary.

**W^X / I-12 — the soundness crux.** The patcher self-modifies `.text` but
**never makes an executable page writable.** It writes through a *transient
RW-not-X alias* of the target page (a fresh scratch VA mapped `RW + PXN/UXN`,
torn down immediately after); the canonical `.text` mapping stays `RO + X` and
the P3-Bb direct-map alias stays `RO + XN` throughout. So **no page is ever
simultaneously writable and executable — I-12 holds at mapping granularity, never
violated, not even momentarily.** After the writes, the pass does the
ARM-ARM-B2-mandated instruction-cache maintenance on each modified line — `dc
cvau` (clean to PoU) → `dsb ish` → `ic ivau` (I-cache invalidate to PoU) → `dsb
ish` → `isb` — so the primary's fetch stream sees the new instructions. The pass
runs IRQ-masked.

**Correctness + fallback.** LL/SC is the always-correct default: an unpatched
site (A72, or any entry the pass skips) is correct by construction, so a patcher
bug fails *safe* (slower, never wrong). The pass is idempotent (run once; a
re-run would re-copy identical bytes). The per-op LL/SC ↔ LSE equivalence is a
local argument (same acquire/release memory-order semantics, same operand
register, same width).

**Audit-bearing.** Self-modifying `.text` + the I-12 interaction. A focused round
prosecutes: the RW-not-X-alias bound (no W&X window at any instant), the
cache-maintenance completeness (every modified line; the point-of-unification
reasoning), the per-op LL/SC ↔ LSE equivalence (memory ordering + width), the
NOP-pad fit (`orig_len ≥ alt_len`), idempotency, and the strictly-pre-`smp_init`
ordering. The `ARCHITECTURE.md §25.4` + `CLAUDE.md` audit-trigger rows land **with
the W1.5 impl** (the W2/W3 pattern; §10). **No new TLA+ spec** — the pass is
sequential boot-time code, its soundness a per-op equivalence + a bounded-window
argument, validated by prose + the audit per the 2026-05-23 spec-to-code
broadening.

**Deferred detail.** The exact op/size/order table, the `atomic_lse.h` macro
shape, and the mmu scratch-map helper are authored at W1.5 implementation time
(the `POUCH-DESIGN.md` deferred-per-chunk-detail pattern). W1.5 is its own
sub-chunk with its own audit; it lands after W1 and before W2.

---

## 4.6 W1u — the USERSPACE v8.0 floor (outline-atomics)

**W1 retargeted the kernel and stopped there.** Its Toolchain line names exactly
one file (`cmake/Toolchain-aarch64-thylacine.cmake`) and its Scope line says so
outright. But §3 declares the v8.0 floor **the binding compile target** — and
userspace never came down with the kernel:

| Component | flag | file |
|---|---|---|
| kernel | `-march=armv8-a` | `Toolchain-aarch64-thylacine.cmake` |
| userspace C | `-march=armv8-a+lse+pauth+bti` | `Toolchain-aarch64-userspace.cmake` |
| userspace Rust | `target-feature=+lse,...` | `usr/.cargo/config.toml` |
| pouch / ports | `-march=armv8-a+lse+pauth+bti` | `Toolchain-aarch64-pouch.cmake` + `tools/build.sh` |

**Measured consequence (#71, 2026-07-28):** on `-cpu cortex-a72` the kernel boots
and passes **1209/1209** — the first real v8.0-core validation of W1/W1.5, and
they work — and then userspace dies:

```
user fault: pid=1852 reason="snare:ill" pc=0x004067e0 -- terminating Proc
  4067e0: 08e8fec9   casalb w8, w9, [x22]      <- FEAT_LSE, in the Rust allocator
```

**111 of 172 aarch64 ELFs carry LSE instructions — but only 101 of them carry
LSE that can actually fire.** The distinction is the whole shape of the fix, and
it is measured, not assumed: disassembling every binary and asking, per LSE
instruction, whether a runtime flag test guards it gives

| kind | binaries | LSE insns | guarded? |
|---|---|---|---|
| **Go** | 9 | **5087** (85%) | **yes** — every one branches on `runtime.arm64HasATOMICS` |
| Rust | 91 | 234 | no |
| pouch C/C++ | 10 | 659 | no |
| native C | 0 | 0 | — |

**Go is already safe and needs no change.** At `GOARM64=v8.0` (the default,
which we never override) the Go compiler emits *both* an LSE and an LL/SC path
behind a `ldrb`/`tbz` on `runtime.arm64HasATOMICS` — fed by `cpu.ARM64.HasATOMICS`
← `hwcapInit` ← the `AT_HWCAP` word the CF-4 A work already wired. Go holds 85%
of the tree's LSE instructions, so counting instructions rather than *reachable*
ones overstates the defect by an order of magnitude.

What remains is 893 unguarded instructions across 101 binaries, and the tail is
the point: `alloc-smoke` has only two, in `ThylaAlloc::alloc`'s init lock, and
that is enough to kill it. So on the RPi 400 — §3's *named first bare-metal
board* — Thylacine would boot and then fail to run most of its own userland.

### The technique: outline-atomics (user-voted 2026-07-28)

§4 rejected `-moutline-atomics` **for the kernel**, and gave kernel-scoped
reasons: a kernel detects its CPU at boot, so it should not pay a call+branch on
every atomic, and Linux passes `-mno-outline-atomics` for exactly that reason.
That paragraph also names outline-atomics, correctly, as *"a **userspace**
portability technique (glibc / distro binaries that must run on any ARMv8
part)"*. **None of the rejecting reasoning transfers to userspace**, which has no
boot-time patcher. So the two halves of the system deliberately differ:

- **kernel** — inline LL/SC + the W1.5 boot-time alternatives patcher (zero
  steady-state branch).
- **userspace** — `-moutline-atomics`: one binary, LL/SC on v8.0, LSE on v8.1+.

**PAC/BTI are not implicated.** `paciasp`/`bti c` are HINT-space and NOP on cores
lacking the feature (§4 says so; the disassembly agrees). **LSE is the only true
`#UD` wall on A72**, so this touches exactly one flag per toolchain.

### The mechanism, verified before adoption (not assumed)

`-moutline-atomics` (clang) / `-C target-feature=+outline-atomics` (rustc) emit
`bl __aarch64_cas1_acq_rel`-style calls instead of inline atomics. The helper:

```
__aarch64_cas1_acq_rel:
  ldrb w16, [x16, #...]   ; __aarch64_have_lse_atomics
  cbz  w16, .Lllsc        ; 0 -> LL/SC
  casalb w0, w1, [x2]     ; 1 -> LSE
```

Four facts checked against real toolchain output, all four holding:

1. **Both languages emit the same helper.** clang `--target=aarch64-…
   -moutline-atomics` and rustc `--target aarch64-unknown-none -C
   target-feature=+outline-atomics` each produce an undefined
   `__aarch64_cas1_acq_rel`.
2. **Rust already ships the helpers for `target_os = "none"`.** Rust's
   `libcompiler_builtins` for `aarch64-unknown-none` **defines 52** of them, and
   a `no_std` binary using them **links**. (The concern that
   `compiler_builtins` gates aarch64 outline-atomics on `target_os = "linux"`
   was checked and is **not** the case for the shipped rlib.)
3. **C gets them from the already-vendored source.**
   `third_party/compiler-rt/builtins/aarch64/lse.S` is present but excluded from
   the build — `tools/build.sh` states the reason: `+lse` inlines the atomics so
   the helpers are never called. Flipping the flag flips that premise.
4. **It FAILS SAFE.** `__aarch64_have_lse_atomics` links as a **BSS** symbol —
   zero-initialised — so the helper takes the LL/SC path unless something
   actively sets it. **Correctness on A72 therefore requires no runtime wiring at
   all**; it is the same "an unpatched site is correct by construction" property
   W1.5 has, and it means a bug in the detect-and-set path can only cost speed,
   never correctness.

### Consequence for sequencing

Because (4) makes correctness independent of detection, W1u splits into two
independently-safe steps:

- **W1u-a — correctness. LANDED 2026-07-28.** Flip the userspace toolchains to
  `-march=armv8-a -moutline-atomics` (keeping `-mbranch-protection=pac-ret+bti`)
  and build `lse.S` into the pouch compiler-rt. Every target then runs
  everywhere; LSE-capable cores temporarily run LL/SC. As built:

  | site | change |
  |---|---|
  | `usr/.cargo/config.toml` | `+lse` -> `+outline-atomics` (PAC/BTI feats kept) |
  | `cmake/Toolchain-aarch64-pouch.cmake` | C flags + `CMAKE_ASM_FLAGS_INIT` |
  | `cmake/Toolchain-aarch64-userspace.cmake` | plain `-march=armv8-a`, **no** outline (see below) |
  | `tools/pouch-clang` | the wrapper's own `-march` |
  | `tools/build.sh` | 8 C/C++ sites + 2 ASM sites + the compiler-rt recipe |

  Two asymmetries are deliberate. **Native C** (`aarch64-none-elf`) gets the bare
  v8.0 floor and *not* `-moutline-atomics`: its link line is `-nostdlib
  -Wl,--no-undefined` with no compiler-rt, so a `__aarch64_*` call would be a
  link error. What makes omitting it safe is that at the floor clang lowers an
  atomic to an inline LL/SC loop needing no helper — not an absence of atomics
  (`thread-probe` uses them; it simply gets `ldaxr`/`stlxr`).
  **compiler-rt itself** likewise stays outline-free — it *is* the helpers' home
  archive, so compiling it to call them would be self-referential. Result: **0 unguarded LSE across all 172 binaries** (from
  893), and `THYLACINE_CPU=cortex-a72` reaches `Thylacine boot OK` with
  1209/1209, 0 `snare:ill`, 0 EXTINCTION.

  The 125 `lse.S` variants mirror the vendored CMakeLists' own
  pattern x size x model loop (16-byte forms exist only for `cas`:
  6*5*5 - 5*1*5 = 125); the count is asserted in the recipe, and the archive
  verification now gates on `__aarch64_*` being defined so a missing helper
  fails at the sysroot step rather than three build stages later.

  **Note on `+outline-atomics` in rustc**: it is not a *stable* target-feature
  and rustc warns once per crate. The emitted code was verified directly
  (helper call + gated helper body) and the toolchain version is pinned, so the
  warning is noise rather than risk — but a rustc bump should re-check the
  codegen, not just the build.
- **W1u-b — performance. LANDED 2026-07-28.** Set `__aarch64_have_lse_atomics`
  at startup from `AT_HWCAP & HWCAP_ATOMICS`. The truth source already existed —
  `arch/arm64/hwfeat.c` exports `THWCAP_ATOMICS` (bit 8), landed by the CF-4 A
  AEAD work — so this is a wire-up, not a new kernel surface. **The kernel is
  byte-unchanged.**

  The two userspace worlds need separate wiring because they get their helpers
  from different runtimes, and *neither* runtime sets the flag on a bare target:

  | world | flag defined by | set by |
  |---|---|---|
  | Rust (91 bins) | Rust's `compiler_builtins` (hidden, zero-init BSS) | `libthyla-rs`'s `_start` |
  | pouch C/C++ (5 bins) | compiler-rt `cpu_model/aarch64.c` | a priority-90 ELF constructor |
  | Go (9 bins) | — | *nothing to do*: Go gates on its own `runtime.arm64HasATOMICS`, already fed by `AT_HWCAP` |
  | native C | — | *nothing to do*: no outline atomics (inline LL/SC; see W1u-a) |

  **Rust.** `_start` already walked the auxv for `AT_VDSO_CLOCK`; that walk
  generalises to service every tag it cares about, and `AT_HWCAP` bit 8 now
  publishes into the flag byte the helpers load. One walk, one `stlrb`.

  **pouch.** compiler-rt's detection is a per-OS `#if` chain ending in `#else /*
  leave it false */` — Thylacine lands there. The missing arm is supplied by
  `usr/lib/pouch/compiler-rt/aarch64-thylacine.c`, which **textually includes**
  the vendored `cpu_model/aarch64.c` and appends the constructor;
  `build_compiler_rt` compiles that in place of the vendored file. Three
  variants were live and only this one is both linked and durable:

  - a `#elif defined(__thylacine__)` arm inside `third_party/compiler-rt` reads
    best, but the drop is byte-pristine (Thylacine's other `__thylacine__` arm
    lives in the LLVM fork, CL-3b) and an edit there is **silently lost on a
    re-vendor** — the failure mode is a perf regression nobody notices;
  - `-D__linux__` for that one TU would take their Linux arm verbatim, but it
    also silently re-routes the FMV block below it;
  - a separate object holding only the constructor would **never be linked** —
    an archive member is pulled in only to resolve an undefined symbol, and
    nothing references a constructor.

  Textual inclusion puts the constructor in the same object that *defines* the
  flag, so it arrives exactly when outline atomics do; a re-vendor that moves
  the file is a build error, not a silent regression. The recipe additionally
  asserts the object has a non-empty `.init_array` — the constructor is the
  whole point and would otherwise die quietly.

  **Proof.** Both `/alloc-smoke` (Rust) and `/pouch-hello` (C) assert
  *agreement*: `__aarch64_have_lse_atomics == (AT_HWCAP & HWCAP_ATOMICS)`, then
  drive a real helper and check the arithmetic. Agreement — not a fixed value —
  is the CPU-independent form: it fails on an M2 stuck on LL/SC *and* on an A72
  claiming LSE, and both provers are boot-fatal, so it holds on every gate. A
  `hwcap != 0` guard keeps it from passing vacuously (the kernel always reports
  at least FP|ASIMD).

  **Measured** (`cpubench atomics` — a same-binary A/B that clears the flag,
  restores it, alternates 5 rounds and keeps the min per arm; it never *sets*
  the flag, since forcing the LSE arm on a v8.0 core is a `snare:ill`):

  | host | LL/SC arm | native arm | |
  |---|---|---|---|
  | M2 (HVF, FEAT_LSE) | 4.72 ns/op | 4.16 ns/op | **1.13x** |
  | Cortex-A72 (TCG) | 22.054 ns/op | 22.004 ns/op | both LL/SC, as they must be |

  The A72 row is the methodology check, not a result: with no FEAT_LSE both
  phases run identical code, and they land within **0.2%** — so the harness's
  noise floor is ~0.2% and the M2 delta is ~65x that. Signal, not drift.

  Read 1.13x for what it is. W1u-a cost two things — inline LSE became a *call*,
  and the call took the *LL/SC arm*. W1u-b recovers only the second. The
  call-and-branch wrapper (`bl` / `adrp` / `ldrb` / `cbz` / `ret` around one
  instruction) is inherent to outline-atomics and nothing recovers it: it is the
  price of one binary running on both v8.0 and v8.1+, which is the W1u premise.
  The measurement is also *uncontended*, which is where LL/SC looks best — a
  contended line makes its retry loop live. So 1.13x is a floor on the win and
  **not** "the W1u-a regression, undone".

**Verification bar.** `THYLACINE_ACCEL=tcg THYLACINE_CPU=cortex-a72` must reach
`Thylacine boot OK`. This is load-bearing and non-obvious: the default
`tools/test.sh` runs HVF `-cpu host` (an M2 — LSE present), so **a green default
gate cannot detect an LSE regression**. The A72 boot is the only gate that can,
and it joins the standing matrix for any change to these flags. Since #91 it has
an enforcer rather than only a sentence: `make test-a72`.

### The floor's guard (#91)

`#71` shipped for months because **nothing checked**. `tools/check-v80-floor.py`
is the check, run automatically at the tail of `build_ramfs` — the chokepoint
every ramfs bake passes through, so a new toolchain site cannot ship an
above-floor binary without meeting it. It is deliberately fatal and has no skip
switch, because a guard that can be waved past is the state we were already in.

Two checks, because they fail differently:

| check | what it proves | blind to | cost |
|---|---|---|---|
| **source** | no tracked build input asks for a baseline above `armv8-a` (incl. rust `target-feature=+lse` and a `GOARM64` override) | a vendored `.S` with its own `.arch`, a prebuilt archive, a dependency shipping its own flags | ~0.3 s |
| **binaries** | no shipped aarch64 ELF carries an LSE instruction that a runtime check cannot skip | nothing in the shipped set — it measures the artifact | ~7 s (ramfs); ~6 min with `--all` |

The binary check is the load-bearing one, and #71's own postmortem says why:
`tools/pouch-clang` "was found only because measuring the OUTPUT left 2 ungated
instructions... **Enumerating the files you expect is not the same as measuring
what shipped.**" Three more `-march` sites have appeared since W1u
(`clade-mesa-cross.sh`, `joey.c`, `lsp-probe`) — the same mode, three more times.

**What "gated" means.** Both LSE producers emit the same shape — load a feature
byte, conditionally branch *over* the LSE:

```
outline-atomics (compiler-rt: all C/C++/Rust)   Go runtime (GOARM64=v8.0)
    ldrb w16, [x16, #0x588]                         ldrb w2, [x27, #0x357]
    cbz  w16, .Lllsc                                tbz  w2, #0x0, .Lllsc
    casalb w0, w1, [x2]                             swpalb w2, w3, [x0]
```

So one structural rule covers both. It is deliberately **not** symbol-based: the
shipped clade toolchain (`clang`, `clang++`, `ld.lld`, `clangd`, baked to
`/clade`) is fully **stripped**, so there are no symbols to allowlist — and Go's
`ambush` is stripped too, yet its 887 LSE instructions are correctly read as
gated. Symbol allowlisting would have had to give up on both.

**Scope: userspace only.** The kernel is at the floor too but reaches it a
different way — the W1.5 boot patcher rewrites LL/SC into LSE *in place*, so
kernel LSE lives in `.altinstr_replacement` with no branch before it. It is
gated by `apply_alternatives`, not by a runtime test, and this checker would
correctly call it ungated. Do not point `--binaries` at the kernel ELF.

**The checker proves itself before it is believed.** Every run assembles a
fixture carrying one gated and one ungated LSE and requires the ungated one to
be flagged *and* the gated one not to be. Without that, the whole scan is
satisfiable by a broken system — a wrong `objdump`, an ELF filter matching
nothing, or a mnemonic regex matching nothing all yield "0 ungated", which is
indistinguishable from a clean tree. Two further controls guard the same
direction: zero ELFs found, or zero LSE found across a non-empty set, are both
hard failures rather than a pass.

Verified end-to-end by re-injecting the original defect: putting `+lse` back
into `usr/.cargo/config.toml` and rebuilding makes the source check name the
file:line, and the binary check flag the LSE in `ThylaAlloc::alloc` — the exact
function from the #71 report.

**A build trap this arc walked into, twice.** `tools/build.sh all` reuses a
cached sysroot, and `sysroot_is_stale` originally watched only
`usr/lib/pouch/patches/`. W1u-b's new file lives in `usr/lib/pouch/compiler-rt/`,
so the first full build silently reused a sysroot that predated it and the change
looked inert — the artifact, not the source, is what told the truth. The watch
now covers both directories; a change to the *recipe* (`tools/build.sh` itself)
still needs an explicit `tools/build.sh sysroot`. The durable backstop is the
boot probe: a stale `libclang_rt` fails `/pouch-hello`'s agreement check.

The second trap was in the guard added to catch the first: `llvm-readelf -S … |
grep -q init_array` under `set -o pipefail` reports the *producer's* status, and
a `-q` grep can SIGPIPE it — so it rejected a perfectly good object. Capture the
output, then match it. (Same family as #74: a check that cannot report what it
claims to report.)

---

## 5. W2 — the GICv2 driver (the convergent enabler)

Today `arch/arm64/gic.c` autodetects v2/v3 and **extincts** on v2 ("v2 path
deferred (no test target)"). W2 implements the real GICv2 path.

**GICv2 vs GICv3 deltas the driver must handle:**
- **CPU interface is MMIO (GICC), not `ICC_*` sysregs.** Ack = `GICC_IAR` read;
  EOI = `GICC_EOIR` write; priority mask = `GICC_PMR`; enable = `GICC_CTLR`.
  This is precisely what sidesteps the HVF-on-Apple wall (§2 blocker 2).
- **SPI routing via `GICD_ITARGETSR`** (8-bit per-INTID CPU bitmask) vs v3's
  64-bit `GICD_IROUTER`.
- **No redistributors** (v3-only); SGI/PPI config is in the distributor banked
  region.
- **IPI via `GICD_SGIR`** (write target + SGI id) vs v3's `ICC_SGI1R_EL1`
  sysreg. `kernel/smp.c`'s IPI send path gets a v2 variant.

**HVF MMIO timing (blocker 1):** the assessment showed rapid back-to-back GICD
MMIO under HVF/M2 intermittently yields `ISV=0` → QEMU asserts. The GICv2 driver
must be **HVF-MMIO-safe** — candidate mitigation is a barrier (`dsb`) between
consecutive GIC MMIO accesses (interspersing MMIO empirically hid the assert).
**To be validated empirically when W2 lands** — it is the one residual risk on
the HVF-on-M2 deliverable.

> **Corrected 2026-11-10 (measured; the Mac runner arc, `docs/MAC-RUNNER.md`).**
> Blocker 1 was never timing. The abort's syndrome is valid (`ISV=1`) for a load
> or store of one general register with no writeback, and invalid for a
> writeback or pair form, every time. The kernel's GIC accessors were plain
> volatile accesses, so the compiler chose the form: in the GICv3 `dist_init`
> loop it chose `str wzr, [x10], #0x8` for `GICD_ICFGR`. QEMU's
> `hvf_data_abort` trace shows exactly one `isv=0` abort in a boot, a write at
> IPA `0x08000c0c`, on QEMU 10.0.2 (emulated GICv3) and on QEMU 11.1.3 (Apple's
> in-kernel GICv3) alike; the neighbouring `stur` to `0xc08` arrives with
> `isv=1`. "Intervening MMIO hides it" was the compiler choosing another form
> for a different loop body, and the `dsb` between accesses worked for the same
> reason. Every kernel device access now goes through the fixed-form accessors
> of `arch/arm64/mmio.h` (`tools/check-mmio-forms.py` gates the old idiom). The
> GICv2 `dsb` stays for a different reason: the one after the `GICC_IAR` read
> orders the barrier handler's ticket read after the acknowledge.

**Audit-bearing** (scheduler / IPI surface; I-18 IPI ordering). Follows the
CLAUDE.md audit-trigger discipline for `kernel/smp.c` + the new gic v2 path.

### Implemented (Lazarus W2)

The GICv2 path is built and the v2 detection no longer extincts. As-built:

- **GICC MMIO CPU interface** (`gic_init_v2` maps DTB reg[1]; `gic_acknowledge`
  reads `GICC_IAR`, `gic_eoi` writes `GICC_EOIR`). The GICv2 SGI subtlety:
  `GICC_IAR` carries the **source CPUID** in bits[12:10] for an SGI and
  `GICC_EOIR` must echo it back (ARM IHI 0048B §4.4.5), so the raw IAR is saved
  per-CPU (`g_v2_eoi_token[]`) between ack + EOI. There is exactly one in-flight
  IAR per CPU (handlers run PSTATE.I-masked -- no nesting), so the slot is
  single-writer with no cross-CPU race.
- **SGI/PPI live in the distributor's banked low region** (no redistributor);
  `gic_cpu_config_v2` + `cpu_iface_init_v2` run on each CPU for its own bank.
  `gic_enable_irq`/`gic_disable_irq` route both SGI/PPI and SPI through
  `GICD_ISENABLER(intid/32)`.
- **IPI via `GICD_SGIR`** (TargetListFilter=0, `1 << target` in the
  CPUTargetList byte; v2 caps at 8 CPUs). `kernel/smp.c`'s `smp_resched_others`
  per-target loop is unchanged.
- **HVF-MMIO mitigation**: `v2_w32`/`v2_r32`/`v2_w8` issue a `dsb sy` after every
  GIC access, pacing the trap rate so QEMU/HVF does not see the `isv=0`
  data-abort (corrected 2026-11-10, above: the trap rate was never the cause;
  the barrier's memory clobber made the compiler reload the base after each
  access, which kept it from forming a writeback store). **Empirically validated under HVF on M-series**: `gic_init`,
  the timer, IRQ delivery, and the full kernel boot run clean under
  `-accel hvf -machine virt,gic-version=2`.
- **I-5 reservation**: `kobj_mmio_reserve_kernel_ranges` now reserves the GICC
  region for both `arm,cortex-a15-gic` (QEMU virt) and `arm,gic-400` (Pi 4), so
  a CAP_HW_CREATE driver cannot claim the kernel's IRQ ack/EOI registers.

**Virtual-timer switch pulled in (the HVF dev loop needs it too; task #889).**
Reaching `timer_init` under HVF surfaced a second blocker: the EL1 **physical**
timer (CNTP_*) is hypervisor-reserved on Apple Silicon, so an EL1 guest
`CNTP_TVAL_EL0` write reflects as an `EC=0` undefined-instruction exception. The
fix is the architecturally-correct EL1-guest choice -- the **virtual timer**
(`CNTV_CTL/TVAL_EL0`, `CNTVCT_EL0`, INTID 27 / PPI 11), which works on every
substrate (TCG, HVF, and a direct-EL1 bare-metal boot where CNTVOFF=0 makes the
virtual counter equal the physical). One timebase everywhere; `timer.c` reads
`CNTVCT_EL0` and EL0 gets `CNTKCTL_EL1.EL0VCTEN`. (Bare metal W4 inherits this:
the virtual timer is correct there too.)

**Validation**: default (v3, TCG) 716/716; GICv2 (TCG, smp4) 716/716; the SMP
soundness gate (default + UBSan x smp4/smp8) clean; HVF+GICv2 boots the kernel +
runs deep into the userspace suite on real M-series silicon.

**Owed follow-up (#890) -- CLOSED @0124a8f (W3.5):** under HVF the *userspace*
virtio-mmio drivers tripped the same `isv` assert on their back-to-back register
sequence -- a different layer (userspace driver codegen, not the kernel GIC).
Fixed by routing every userspace device-MMIO access through an ISV-safe
single-instruction `ldr`/`str` primitive (see section 8). The HVF boot now
reaches `Thylacine boot OK` (721/721, 0 isv); it was the last gap to a
100%-green HVF boot.

---

## 6. W3 — the software-RNG fallback (the owed seam)

`kernel/random.c` is RNDR-only. On RNDR-less targets (M2, A72) `SYS_GETRANDOM`
+ `/dev/random` return `-1`, so userspace crypto (corvus, libsodium) cannot get
entropy. ROADMAP already specs "RNDR + chacha20 stir"; W3 implements it.

- A **chacha20 CSPRNG** keyed by a mixed seed from: a kernel **virtio-rng**
  driver (the device is *already attached* in `run-vm.sh` and currently
  unconsumed — real host entropy on QEMU/HVF), `cntpct` jitter, the DTB
  `rng-seed`, and on bare metal the **BCM2711 HW RNG** (`/soc/rng`).
- **RNDR, when present, stirs the chacha20 state** (defense-in-depth) rather
  than being the sole source — so the *same* path works on every target.
- `kern_random_bytes` / `kern_random_seeded` / `SYS_GETRANDOM` keep their
  contracts; callers (corvus C-15) are unchanged.

**Audit-bearing** (CSPRNG quality; the secret-on-disk consumers). The seed
sources + the reseed cadence get a focused round.

### Implemented (Lazarus W3)

A ChaCha20 forward-secure CSPRNG (the OpenBSD arc4random construction) replaces
the RNDR-only baseline. The *same* path runs on every substrate; RNDR is one
stir source, not the gate. As-built:

- **The cipher** (`kernel/chacha20.{c,h}`): a pure, allocation-free ChaCha20
  keystream primitive (DJB reference; the spec name is kept like virtio / 9P).
  Pinned by a unit test against the canonical zero-key/nonce/counter vector, so
  the primitive is proven correct independent of any RNG behavior.
- **The CSPRNG** (`kernel/random.c`): a ChaCha20 context re-keys on every
  keystream-buffer drain (fast key erasure -> backtracking resistance; the
  rekey material is zeroed + never served), serves the buffer tail (each byte
  zeroed in place), and pulls a fresh strong stir every ~1 MiB. `g_rng_seeded`
  is the readiness gate -- false until a strong source has ever contributed,
  monotonic, `kern_random_bytes` returns -1 while false (the prior fail-closed
  contract; `SYS_GETRANDOM` is unchanged). Since vote 18 no EL0 code runs
  while it is false (the refusal below).
- **Seed sources**: DTB `/chosen` `kaslr-seed` + `rng-seed` (host boot entropy),
  CNTPCT jitter, RNDR when present (stir only), and the kernel **virtio-rng**
  driver (the strong/real source). The boot path seeds the pool early
  (`devrandom_init`, DTB + cntpct) then strong-reseeds from virtio-rng right
  after `virtio_init` (`kernel/main.c`).
- **No userspace without a strong seed** (operator vote 18, 2026-10-26). The
  boot's strong reseed is the last chance a strong source gets before any EL0
  code runs. If the pool is still unseeded after it -- RNDR is absent (or
  returned nothing on every read) and no virtio-rng pull succeeded in its three
  tries -- the kernel extincts right there, before the in-kernel test suite
  and before init, with a message naming the two sources that gave nothing
  (RNDR, a virtio-mmio virtio-rng); supplying either is the remedy, and the
  line above it says why the pull failed. On a Raspberry Pi 4 or CM4 (Cortex-A72,
  no virtio) the source is the BCM2711's generator, next bullet. So every process starts on a seeded pool, and because
  `g_rng_seeded` is monotonic, `kern_random_bytes` cannot refuse a caller for
  want of a seed once userspace exists. exec checks anyway, so the contract is
  local: `exec_build_init_stack` draws the frame's 16 AT_RANDOM bytes (musl's
  stack-protector canary and mallocng's secret) before it allocates the frame,
  and a refused draw fails the exec with a log line naming the cause -- execve
  reports EINVAL, its existing catch-all, and a spawned child exits
  `fail-exec` -- so zeros never reach a process. The drawn bytes are scrubbed
  from the kernel stack and from the frame buffer once copied out. Witness:
  `tools/test-fault.sh no_entropy` boots an RNDR-less cortex-a72 under TCG
  with no virtio-rng (`THYLACINE_NO_RNG=1`) and PASSes only on the refusal;
  every green boot elsewhere is its control. Precedent: Fuchsia's
  `kernel.cprng-seed-require.*` panics at boot when a required seed source
  fails; Plan 9's `/dev/random` blocks its readers until the kernel's
  generator has run. Rejected: a jitter source (a VM's timer jitter is not
  entropy the guest can trust), blocking exec until seeded (a sourceless
  machine would hang without a word), failing exec alone (init could not
  start and nothing would say why).
- **The BCM2711's generator** (`arch/arm64/rng200.c`, 2026-12-28): started at the
  Dev's init when it is off, read by the same reseeds as the virtio-rng. A pull is
  all its words or none; a failure bit or a repeated word refuses it and starts the
  generator anew; every wait is bounded. `tools/test-rng200.py` drives it against a
  made-up device; QEMU 11.2 has a model of it. It has not run on a board yet.
- **The kernel virtio-rng driver** (`random_virtio_pull`): the first kernel
  consumer of the P4-F virtio substrate to do a real virtqueue transfer (find
  device-id RNG, negotiate features=0, create queue 0, DRIVER_OK, submit one
  device-writable descriptor, notify, **wall-clock-bounded-poll** the used ring
  (a `RNG_VIRTIO_POLL_MS = 250` ms CNTPCT deadline -- NOT a fixed iteration
  count, since under HVF the native vCPU spin can outrun QEMU's bottom-half
  entropy delivery on a separate host thread; #188), copy, then reset + destroy
  to dormant). `random_reseed_strong` retries the whole pull up to 3 times on a
  transient miss. Serialized by `g_rng_dev_lock`, run OUTSIDE the chacha lock.
  An **all-zero pull is rejected** (treated as a coherency/failure signal ->
  the pool keeps its prior DTB seed), so a non-coherent DMA transport fails
  *safe* (weaker-but-seeded), never silently to zero entropy.
- **I-5**: the kernel now drives the virtio-rng MMIO slot transiently
  (reset-to-dormant between pulls). It is not page-reserved -- the slot shares a
  4 KiB page with up to 7 sibling slots userspace drives -- so it inherits the
  v1.0 virtio-mmio trust posture (kproc-only CAP_HW_CREATE; the kobj_mmio
  overlap check; no userspace driver targets device-id RNG), the same residual
  virtio-blk carries. Documented in `kernel/mmio_handle.c`.

**DMA coherency**: the entropy buffer is Normal cacheable; a `dsb` orders the
used-ring observation before the buffer read -- correct for dma-coherent
virtio-mmio (ARM virt). A non-coherent bare-metal transport (W4) would add a
cache-invalidate; until then the all-zero guard makes a coherency miss fail safe
rather than silently weak.

**Validation**: default (TCG) 721/721 + UBSan 721/721 (+ `chacha20.block_vector`
against the RFC vector + `kern_random.virtio_reseed` driving the device +
`kern_random.virtio_deadline_ticks` pinning the #188 wall-clock-deadline math);
boot log shows `random: virtio-rng reseed OK (40 bytes mixed, polled N iters)`;
the SMP soundness gate (default + UBSan x smp4/smp8) clean / 0 corruption; 0
EXTINCTION. **HVF**: the
kernel virtio-rng pull is confirmed working under HVF on M-series (`primed...
awaiting` -> `reseed OK`, since `-cpu host` has no RNDR) and every kernel virtio
test passes; the full-green HVF boot is gated only by the pre-existing #890
(the userspace virtio-blk-probe's `isv` trip, a different layer).

---

## 7. W4 — RPi 400 board bring-up (the culminating milestone; post-v1.0-sized)

The actual platform port. Lands `arch/arm64/rpi400/` (per ARCH §22's
`<platform>/` model; the first concrete instance). **Large + uncertain; does NOT
gate M1.** Components:

- **Boot protocol**: RPi firmware (`start4.elf` + `config.txt` + `armstub8`)
  loads the kernel at EL2; the kernel does the **EL2→EL1 drop** (QEMU virt enters
  at EL1 directly; bare metal does not). `arch/arm64/start.S` grows the EL2 path.
- **UART**: PL011 + the BCM mini-UART (DTB-driven; the existing `uart.c` path
  should mostly carry over — different base, same PL011 programming model).
- **Mailbox**: the BCM2711 property channel (framebuffer alloc, clock/voltage,
  board info). New driver.
- **Storage — the load-bearing gap**: Thylacine has **only** a virtio-blk path
  (stratumd's `bdev_thylacine`). Real hardware has **no virtio** — it is the
  **EMMC2/SD controller**. W4 needs a new block backend (an SD/EMMC `stm_bdev`
  arm, parallel to `bdev_thylacine`) **OR** USB mass storage **OR** network
  boot. **Storage approach is an open W4-design fork** (§9).
- **USB**: DWC2/xHCI for keyboard input.
- **Framebuffer/HDMI**: via the mailbox (feeds Halcyon, post-v1.0).
- **Entropy -- REQUIRED, not optional** (since vote 18, section 6): the
  Cortex-A72 has no RNDR and real hardware has no virtio-rng, so without a
  kernel driver for the BCM2711 HW RNG (`/soc/rng`, a register read, no DMA)
  the boot refuses userspace. It has to land with the bring-up, before the
  first userspace boot on the board.

W4 stays near its planned post-v1.0 slot (ARCH §4.4). M1 is fully exercisable
under QEMU (TCG + HVF) without any of W4.

---

## 8. Milestones + sequencing

- **M1 = W1 + W1.5 + W1u + W2 + W3.** The same binary boots **QEMU-TCG**
  (gic-version=3 or 2) **AND HVF-on-M2** (gic-version=2, sidestepping the `ICC_*`
  wall) **AND is A72-ISA-ready**. W1 is the LL/SC v8.0 floor (independently
  sound); W1.5 patches LSE back in at boot on capable cores (§4.5); **W1u brings
  USERSPACE down to the same floor via outline-atomics (§4.6)**. Delivers the
  faster-iteration win + the bare-metal groundwork. Bounded; fully testable under
  QEMU.
  - **"A72-ISA-ready" was KERNEL-ONLY until W1u** (#71, 2026-07-28). W1 shipped
    the kernel floor and the milestone read as if the system were ready; in fact
    the kernel passed 1209/1209 on `-cpu cortex-a72` while 101 userspace
    binaries still carried unguarded `+lse` and died on `snare:ill`. The
    milestone is not met until W1u lands **and the A72 boot is a standing
    gate** — the default
    `tools/test.sh` runs HVF `-cpu host` (LSE present) and structurally cannot
    catch this class.
- **M2 = W4.** Actual RPi 400 hardware boot. The culminating, post-v1.0-sized
  platform port.

- **M1's declared END-STATE -- HVF-on-this-host BY DEFAULT (user-decided
  2026-06-06).** The arc is prolonged past W3 to the goal it was always reaching
  for: **the default dev/test loop runs under HVF on the development host (Apple
  Silicon)**, with TCG (`-cpu max` + GICv3) demoted to an *occasional compat
  reference*. TCG is not retired -- it is the only path that exercises RNDR,
  GICv3, and the full `-cpu max` ISA, so it stays the portable, deterministic,
  full-feature check (run before pushes / on GIC / RNDR / atomics-touching
  changes, and on any non-Apple host). **W3.5 -- LANDED 2026-06-06:**
  - **#890 -- the hard gate (FIXED @0124a8f).** The HVF boot now reaches
    `Thylacine boot OK`. The userspace virtio-mmio accessors were emitting
    ISV=0 load/store forms -- pre-indexed writeback (`str wzr,[x13,#0x6c]!`, the
    VirtIO RESET write) + unscaled `stur`/`ldur` -- once LLVM folded the
    `#[inline(always)]` helpers into a register-dense caller; HVF can only
    emulate an MMIO access when `ESR_EL1.ISV=1`. Routed every device-MMIO access
    through a new single-instruction base-only `ldr`/`str` primitive in
    `libthyla_rs::hardware` (the kernel's out-of-line accessors were already
    ISV=1, which is why kernel virtio worked under HVF while userspace tripped).
    721/721 under HVF, 0 isv, 0 EXTINCTION; TCG regression 721/721.
  - **the default flip (DONE).** `tools/run-vm.sh` auto-detects HVF on a capable
    host (Apple Silicon + `kern.hv_support` + qemu-built-with-hvf) and defaults
    to `accel=hvf` + `gic-version=2` + `-cpu host`; every other repo launcher
    (`test.sh` / `ci-smp-gate.sh` / `test-cross-reboot.sh` / `test-fault.sh` /
    `verify-kaslr.sh`) delegates to `run-vm.sh` and inherits the default with no
    change of their own. `THYLACINE_ACCEL=tcg` (+ `make test-tcg` / `make
    run-tcg`) forces the full-emulation compat reference; a non-Apple host
    auto-falls-back to TCG.
  - **full-green HVF validated.** The suite (721/721) + the SMP multi-boot
    soundness gate -- default+UBSan x smp4/smp8, N=10, 40 boots -- run **0
    corruption** under HVF's real-core concurrency, a stronger #860-class race
    test than TCG's round-robin. The gate leans on the multi-boot + soft-warn
    discipline (#865), not single-boot determinism. **M1 is COMPLETE.**
  Deliberately **host-specific** (HVF needs Apple Silicon + macOS) -- the right
  trade for a solo-on-this-host project; TCG remains the fallback for any other
  host / CI.

**Implementation sequencing (user-decided 2026-05-30; re-sequenced 2026-06-05):**
the identity / access / privilege convergence detour (A-2..A-5c) is **complete**.
Lazarus **M1** is now sequenced as the **first of two pre-Utopia arcs** -- Lazarus
M1, then Loom (the io_uring-inverted 9P ring transport) -- both landing before
Phase 7 (Utopia) resumes at U-6d-b. Rationale (user): Utopia brings userspace
apps, and Loom's fast IO should exist before the apps that consume it; Lazarus M1
is the natural first impl (scripture mostly written, the near-term dev-loop win).
**M2 (W4) stays in its post-v1.0 slot** (ROADMAP section 12.1).

---

## 9. Forks — RESOLVED (user signoff 2026-06-05)

- **Arc name**: **"Lazarus" kept** (signed off). The Lazarus-species motif — an
  extinct taxon found alive again; the thylacine leaving the QEMU enclosure for
  real silicon.
- **Hardening posture (W1)**: **PAC / BTI / LSE → runtime-conditional APPROVED**,
  including the TOOLING §10 boot-banner ABI rewording and the ARCH §28 posture
  edit (both land *with* W1, not in the scripture commit). W^X (I-12), KASLR
  (I-16), stack canaries, vectors, IRQ-safety, and extinction stay
  **unconditional** on every target. The A72/Pi400 PAC/BTI gap is a property of
  that silicon, documented not hidden.
- **Atomics lowering (W1 + W1.5) — amended 2026-06-06** (supersedes the original
  `-moutline-atomics` wording in §4). After grounding in the kernel (200+ C11
  `__atomic_*` sites, no compiler-rt linked) + the kernel-idiom research:
  outline-atomics is a *userspace* technique (a call+branch per atomic) that no
  serious kernel uses in-kernel — Linux explicitly passes `-mno-outline-atomics`
  and patches LSE at boot instead. **Resolved (user-voted 2026-06-06):** W1 ships
  the inline **LL/SC v8.0 floor**; **W1.5 builds the Linux-style boot-time LSE
  alternatives-patcher** (§4.5) to restore LSE on capable cores with zero runtime
  cost. The "build the patcher now" path was chosen over "floor now, patcher
  later" per the deeper-build directive ("we don't care about cost or scope, only
  the system").
- **M1 scope + roadmap slot**: **M1 = W1 + W1.5 + W2 + W3 lands now as a
  pre-Utopia arc** (ROADMAP §8.0a); **W4 stays post-v1.0** (ROADMAP §12.1). M1 is
  fully testable under QEMU (TCG + HVF).
- **Board reconciliation**: v8.0 floor + **Pi 400 first** (the board-agnostic
  v8.0 baseline → widest compatibility; both Pis are GIC-400/GICv2). ARCH §4.4
  reconciled at W1 / W4.
- **HVF-on-M2 commitment level**: a target with **one known residual risk**
  (blocker 1, the GICv2-MMIO `ISV=0` timing heisenbug); framed as "expected to
  work, validated empirically at W2," not a hard guarantee.
- **W4 storage** (SD-EMMC driver vs USB-MSC vs netboot): deferred to W4 design.
- **CI baseline (REVERSED 2026-06-06; EXECUTED via W3.5):** the original
  decision -- "stays `-cpu max` + GICv3; HVF + bare metal as additional
  matrices" -- is superseded by the M1 end-state above (§8). **HVF-on-this-host
  (`-cpu host` + GICv2) is now the DEFAULT dev/test loop** (the W3.5 default
  flip landed 2026-06-06: `run-vm.sh` auto-detects HVF, every launcher inherits
  it); **TCG (`-cpu max` + GICv3) is demoted to the occasional compat
  reference** (the unique exerciser of RNDR / GICv3 / full-`-cpu max` ISA, and
  the only host-portable path -- `THYLACINE_ACCEL=tcg` / `make test-tcg`). The
  W3.5 workstream (§8) executed the reversal in full: #890 fixed -> the default
  flip -> full HVF validation (suite + 40-boot SMP gate, 0 corruption).

---

## 10. Scripture cross-references / reconciliations (this commit)

- **New**: this doc (`docs/PORTABILITY.md`) — the binding arc design.
- **`ARCHITECTURE.md`**: §4.4 (first bare-metal board: Pi 5 → reconciled to the
  v8.0 floor + Pi 400 first; Pi 5 secondary), §22 (the `<platform>/` model — this
  arc is its first concrete instance), §28 (the hardening posture: PAC/BTI/LSE →
  runtime-conditional; W^X/KASLR/canaries/vectors/IRQ/extinction stay
  unconditional). Pointer notes added here; the full §28 invariant-table edit
  lands with W1.
- **`ROADMAP.md`**: **registered 2026-06-05** — Lazarus M1 is a scheduled
  pre-Utopia arc (§8.0a, the first of two, ahead of Loom); the bare-metal §12.1
  sprint is reconciled to its W4 (Pi 400 first).
- **`TOOLING.md` §10**: the boot-banner hardening line becomes
  runtime-feature-reflective (lands with W1). The `run-vm.sh`
  `THYLACINE_ACCEL`/`THYLACINE_CPU`/`THYLACINE_GIC` toggles already landed
  (`52d5663`).
- **`CLAUDE.md`** + **`ARCHITECTURE.md` §25.4**: the audit-trigger surface table
  gains the boot-time LSE-patcher (W1.5), the GICv2 driver (W2), and the
  software-RNG (W3) rows — each in the PR that lands that workstream (the W1.5
  patcher is audit-bearing: self-modifying `.text` vs W^X / I-12, §4.5).

No code in this commit. Per-workstream detailed design (especially W2's GICv2
register map + W4's board layout) is authored at implementation time, the way
`POUCH-DESIGN.md` deferred per-chunk detail.

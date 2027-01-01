# Thylacine OS — Development Tooling and Agentic Loop

**Status**: Phase 0 supplementary, 2026-05-04. This document describes the development environment, the QEMU-based feedback loop, and the agentic autonomy model that enables scalable kernel development.

**Companion documents**: `VISION.md`, `COMPARISON.md`, `NOVEL.md`, `ARCHITECTURE.md`, `ROADMAP.md`, `CLAUDE.md`.

**Audience**: Claude Code instances working on Thylacine, plus human developers who want to understand the development workflow.

Read this alongside `ROADMAP.md`. The tooling described here is not optional infrastructure — it is the mechanism that makes the phase plan executable.

---

## 1. The development target

Primary: **QEMU `virt` machine, ARM64**, running under Hypervisor.framework on an Apple Silicon Mac. ARM64 guest on ARM64 host = hardware virtualization, no instruction translation, near-native performance.

This means:
- Fast boot cycles (target: < 5 seconds from `qemu` invocation to shell prompt; tightens to < 3s at v1.0 per `VISION.md §4.5`).
- No SD cards, no physical hardware, no reflashing during development.
- Full control over the machine: pause, snapshot, restore, kill.
- The host filesystem is accessible to the guest via VirtIO-9P (see §4).

Do not overfit code to QEMU. All peripheral addresses, IRQ numbers, and memory regions are read from the DTB. No `#ifdef QEMU`. The same kernel binary targets QEMU `virt` and Raspberry Pi 5. See `ARCHITECTURE.md §22`.

---

## 2. The `tools/` directory

The `tools/` directory is a first-class part of the repository. It is not a collection of scripts that grew organically — it is designed infrastructure with the same discipline as the kernel source. Every tool is documented; every tool has a defined interface.

```
tools/
  run-vm.sh           ← launch QEMU with the correct flags
  deploy.sh           ← update kernel/binary in running VM via 9P share
  build.sh            ← full build wrapper around CMake + Cargo
  test.sh             ← run the test suite against a running VM
  snapshot.sh         ← save/restore QEMU VM state
  screendump.sh       ← QMP scanout capture to PNG (the "agentic eyes"; §3.1)
  netboot/            ← Pi 5 TFTP netboot setup (post-v1.0 / v1.1 candidate)
```

These tools are written *before* Phase 1 kernel code. A working `run-vm.sh` that boots a minimal ARM64 stub and prints to UART is the first deliverable of the project. Everything else builds on it.

The build wrappers (`build.sh`, top-level `Makefile` targets) are thin shell wrappers around CMake (kernel, per `ARCHITECTURE.md §3`) and Cargo (Rust userspace). The wrappers exist to keep developer ergonomics simple; the underlying build systems are CMake + Cargo as committed in scripture.

---

## 3. `tools/run-vm.sh` — the canonical QEMU invocation

The VM is always launched via `run-vm.sh`. Direct `qemu-system-aarch64` invocations are not used — they diverge and accumulate inconsistencies.

**Canonical flags:**

```sh
qemu-system-aarch64 \
  -machine virt,gic-version=3 \         # GICv3 explicit (autodetect-friendly DTB)
  -cpu max \                            # all available ARM extensions for QEMU
  -smp 4 \                              # 4 vCPUs (default; up to 8 for SMP test)
  -m 2G \                               # 2 GiB RAM (default)
  -kernel build/kernel/thylacine.elf \  # ELF loaded directly, no bootloader
  -append "earlycon=pl011,0x09000000" \ # kernel cmdline
  -serial mon:stdio \                   # UART → host stdout; QEMU monitor on Ctrl-A
  -nographic \                          # no graphical window (Phase 1-5)
  -virtfs local,path=./share,\
    mount_tag=host0,security_model=none,id=host0 \  # 9P host share (see §4)
  -drive file=build/disk.img,\
    format=raw,if=virtio \              # VirtIO block device
  -netdev user,id=net0 \                # user-mode networking
  -device virtio-net-pci,netdev=net0    # VirtIO network
```

**Accel default (since Lazarus W3.5, 2026-06-06):** `run-vm.sh` **auto-detects HVF** on a capable host (Apple Silicon + `kern.hv_support` + a qemu built with hvf) and defaults to `accel=hvf` + `gic-version=2` + `-cpu host` — the fast dev/test loop, the M1 end-state (`PORTABILITY.md §8`). The `-machine virt,gic-version=3 -cpu max` (TCG) flags shown above are now the **occasional full-emulation compat reference** (the unique exerciser of RNDR / GICv3 / full-ISA, and the only host-portable path); force it with `THYLACINE_ACCEL=tcg` (or `make test-tcg` / `make run-tcg`). A non-Apple host auto-falls-back to TCG. `THYLACINE_ACCEL` / `THYLACINE_CPU` / `THYLACINE_GIC` override explicitly.

**`THYLACINE_NOSTORM=1` declines the CL-5 build storm (#102).** The storm
(`usr/joey` `clade_storm_gate`) runs pre-login on any **clade-baked** pool and
costs **266-301 s per boot under TCG**, against LS-CI's **300 s** login budget —
so a pool minted for the GL/clade gate made every interactive scenario fail by
timeout with a *perfectly healthy* guest, its log ending mid-compile. The two
gates wanted different pools and nothing said so. `THYLACINE_NOSTORM=1` adds a
`thylacine.nostorm` token to `-append`, which joey reads back through the `/hw`
FDT mount (the `thylacine.nowatchpoint` channel, reused) and reports out loud.
`tools/test-interactive.sh` sets it by default; `tools/test.sh` does not, so the
**CL-5 charter proof still runs unconditionally on the normal boot** — it simply
stops being repeated 32 times by a harness that is not testing it. This removes
the mismatch rather than detecting it: one pool now serves both gates.
`THYLACINE_NOSTORM=0` (or unset) runs the storm.

**`THYLACINE_DOUBT_CLEAN=1` looks for whoever writes to memory that is free.** A page that was
wiped when it came back says that it is clean, and the next allocation that promises zeros
believes it (`PG_CLEAN`, ARCHITECTURE 6.3). A kernel with tests reads each such page before it
believes it, but only while its suite runs. With this knob (the token `thylacine.doubt-clean`)
it does so for the whole run, drivers and programs included, and a page that is not clean stops
the machine: "a page that says it is clean is not". Any gate takes it. Do not measure a time
with it.

The token array **composes** — `append_tokens+=(...)`, never `append_flags=(...)`.
A plain assignment would silently drop `nowatchpoint` the moment a second token
was added, re-wedging #70 under TCG. Membership is tested against `"1"`, not with
`-n`: `-n` is true for the string `"0"`, which would make the documented way to
turn this *off* dead on arrival — the same defect this arc found in
`NP3_HOSTPORT`.

**`-cpu max`** is preferred over `-cpu cortex-a76` for the TCG compat reference: it exposes every ARMv8.5+ extension QEMU emulates (PAC, MTE, BTI, LSE, SVE), which the hardening stack relies on per `ARCHITECTURE.md §24`. Under HVF the guest sees the host CPU via `-cpu host` (measured on the M2, 2026-11-10: LSE+PAC, **no BTI** -- HVF reports `ID_AA64PFR1_EL1 = 0` and the banner reads `features: PAC,LSE,CRC32`; no RNDR — the kernel CSPRNG seeds from virtio-rng instead, Lazarus W3). For Pi 5 hardware testing, the actual Pi 5 CPU (Cortex-A76, ARMv8.2) provides PAC+LSE but not MTE/BTI; the kernel detects and adapts at boot.

**Flags to add as phases progress:**

```sh
  -device virtio-gpu-pci \              # Phase 8: framebuffer (Halcyon)
  -display sdl \                        # Phase 8: display window on host
  -device virtio-keyboard-pci \         # Phase 8: keyboard input
  -device virtio-mouse-pci              # Phase 8: mouse input
```

`run-vm.sh` accepts arguments:
- `--snapshot <name>`: restore from a saved snapshot before boot.
- `--gdb`: expose GDB stub on port 1234 (`-s -S` flags), wait for debugger.
- `--cpus <n>`: override vCPU count. Default 4; use `--cpus 8` for SMP stress (Phase 8 exit criterion).
- `--mem <M>`: override RAM. Default 2G.
- `--no-share`: disable VirtIO-9P host share (for isolation testing).
- `--virgl`: enable VirtIO-GPU virgl 3D (post-v1.0).

**Display backend (`THYLACINE_DISPLAY`, the fbcon era — #31):** headless
(`-nographic`) stays the default (the CI/agent loop). `=cocoa` opens the
interactive window — the human path to the Aurora console (switch the
window's View menu to the virtio-gpu console; serial stays on the
launching terminal). `=vnc:N` serves the gpu0 console on
`127.0.0.1:590N` — the headless live-display mode
(`tools/interactive/ls-gfx-live.exp` + `tools/rfb-refresh.py` drive it;
in this mode the vestigial `gpu-mmio0` device is dropped so the gpu0
console binds QemuConsole 0, which a VNC client attaches to).
`=egl-headless` is the Warp arc's headless GL backend on a Linux GL host
(the `-gl` device models need it; every `RESOURCE_FLUSH` there is a
full-frame host readback into QEMU's console surface — measured 17 ms of
every direct frame on thyla-pi/V3D, GPU-DESIGN §4.5.12). `=dbus-gl`
(`-display dbus,p2p=on,gl=on`, Warp-C C-4) is the same render-node GL
context with NO listener and no readback: nothing can look at it
(no screendump, no VNC), so it is the measurement lane for the guest's
own present costs and only that (`WARP_DISPLAY=dbus-gl
tools/warp-host.sh decomp gl`). Both drop `gpu-mmio0` like `vnc:N`.
`=dbus` (`-display dbus,p2p=on`, no GL) is the display a client attaches
to: the Mac app (`macrunner/app`, `docs/MAC-RUNNER.md` 4.2) or a probe
hands QEMU one end of a socket pair over QMP (`getfd` + `add_client`) and
registers a listener on console 0; the scanout is the guest's 2D
resource, so QMP `screendump` reads the same picture. `=app` is that
backend as the gpu deployment (`thylacine.display=gpu`, serial quiet
after boot): what the app runs. Both drop `gpu-mmio0`.

**Another QEMU (`THYLACINE_QEMU=<path>`):** the launcher and everything that
starts guests through it run that program instead of the `qemu-system-aarch64`
on PATH. It is how the guest is tested on the QEMU the Mac app ships:
`macrunner/helper/build.sh` leaves that one, as a plain program, in
`build/macrunner/helper/qemu-system-aarch64` (`docs/MAC-RUNNER.md` 4.6; it has
HVF alone, no TCG and no `-virtfs`, so it wants `THYLACINE_NO_SHARE=1`). The
program has to have that file name, by which the interactive harness finds its
guests, and one that does not run is refused.

**N is ALLOCATED, never hardcoded (#127).** `lc_pick_vnc_display`
(`tools/interactive/lib.exp`) derives a per-tree base from the repo's
absolute path and then bind-probes upward from it (range `:32..:95` =
TCP 5932..5995). Both defences are load-bearing and close different
holes: the path-derived base keeps two checkouts of this repo — the main
tree and the aux worktree — from ever contending, while the probe steps
over a stale QEMU still holding the base. A fixed display number is a
*deterministic* collision, which retries cannot help: every attempt
re-picks the same port, so the budget is spent re-failing (observed 3/3,
with the VM never starting and the scenario reported as INFRA). QEMU's
own `to=` range-scan is not usable here because the harness must know the
number to point `rfb-refresh.py` at the same display. `LS_CI_VNC_DISPLAY`
pins it manually (honoured verbatim, not probed).

**The rest of the sweep.** Two other fixed host ports exist, both left as-is
with reasons rather than silently passed over:

- `THYLACINE_GUESTFWD_HOSTPORT` (default 28099, `run-vm.sh`) — off by
  default, set only by `tools/np3-bench.sh`. Its documented `NP3_HOSTPORT`
  escape hatch was *dead*: the bench moved its host server but never
  forwarded the value, so run-vm.sh kept forwarding to 28099 and the guest
  dialled a closed port — every metric degrading to a benign-looking SKIP.
  Now forwarded, and the server binds in its main thread so a taken port is
  a hard exit naming the knob, not a daemon-thread traceback in a redirected
  log.
- `26000` in `ls-gfx-mp.exp` — the Quake protocol default, implicit in both
  the host server and the guest client rather than passed anywhere, so
  moving it means plumbing `-port` through both. It also SKIPs without the
  optional host `tyr-quake`, and its connect leg is already declared
  best-effort (slirp routing is environment-dependent), so a collision
  degrades to an outcome the scenario already tolerates instead of failing
  the gate. Same class, materially lower stakes; fix it if it ever runs
  concurrently for real.

### 3.1 Agentic eyes — `tools/screendump.sh` (QMP scanout capture)

The graphics arc's capture step (G-0; `TAPESTRY.md` §18.9). Captures the
running VM's virtio-gpu scanout to a PNG over the QMP socket `run-vm.sh`
opens by default (`build/qmp.sock`; disabled by `THYLACINE_NO_QMP=1`):

```bash
tools/screendump.sh out.png                 # capture gpu0 head 0
tools/screendump.sh -v out.png              # + verify the P4-L 4-quadrant
                                            #   test pattern (red/green/blue/white)
tools/screendump.sh -c out.png              # + verify the Aurora console (G-4:
                                            #   exact Bonfire bg dominant + fg text;
                                            #   G-5: + blend-integrity edges)
tools/screendump.sh -c -F frame.ppm         # offline: verify an existing P6 PPM
                                            #   (no QMP/VM; the regression path)
tools/screendump.sh -P out.ppm              # capture a raw P6 PPM instead of PNG
                                            #   (pixel tools; G-6 battery asserts)
tools/ppm-sample.py out.ppm X Y             # print "R G B" at (X,Y) of a P6 PPM
tools/screendump.sh -s SOCK -d DEV -H N ... # explicit socket / qdev id / head
```

Properties (all empirically verified at G-0):

- **Headless-safe.** QEMU maintains the QemuConsole surface for a bound
  scanout regardless of display backend, so capture works under the
  standing `-nographic` invocation — no `-display` change, no VNC needed.
  The capture targets the `gpu0` qdev id — since G-1 that is the
  `virtio-gpu-pci` device (owned by tapestryd since G-3; the one-shot
  kernel-test probe's virtio-mmio device is `gpu-mmio0`) — so console
  muxing never misroutes it. `tools/test.sh` runs the per-boot scanout
  gate on every boot (and therefore in every `ci-smp-gate` boot);
  `THYLACINE_GPU_GATE=0` opts out. Since G-4 the gate is `-c` (the
  Aurora CONSOLE signature — the boot presenter is the fbcon, not the
  demo pattern) plus a bounded retry-compare liveness leg (the cursor
  blink / prompt arrival must eventually change a dump); `-v` remains
  the dev-tool verify for manual `tapestry-demo` runs. G-4 also adds
  `tools/qmp-sendtext.sh` — QMP `input-send-event` typing on the
  display-bound PCI keyboard (`kbd-pci0`), the `ls-gfx` scenario's
  graphical-input leg.
- **PNG is native** (QEMU ≥ 7.1 `screendump format=png`); `-v` takes a
  PPM sibling dump and asserts the four quadrant-center colors, then
  deletes it.
- **`-c` includes a blend-integrity pass** (G-5; the #35 packed-lane
  class): the bg/fg counts are blind to antialiased EDGE pixels — where
  #35's violet fringing lived while glyph cores stayed exact — so every
  pixel 8-adjacent to an exact-fg core that is neither exact bg nor
  exact fg must sit inside the per-channel `[bg,fg]` envelope (±6); >5%
  outside fails. Legitimate cross-color glyph junctions measure ~2%,
  the #35 formula ~15% for the default fg — the threshold splits both
  with margin. `-F FILE.ppm` runs `-v`/`-c` offline against a saved
  frame (no QMP, no VM); `tools/test-screendump-edge.sh` is the
  standing non-vacuity regression — it synthesizes a frame with the
  literal pre-#35 buggy blend and asserts `-c -F` fails it on the
  blend-integrity arm (and passes the correctly blended twin).
- **Capture requires a LIVE driving Proc.** At driver-Proc reap the RW-7
  proc-death quiesce (`kernel/virtio.c::virtio_mmio_reset_in_range`)
  resets every virtio device in the dying Proc's MMIO window — required
  for DMA soundness (no in-flight device write into freed KObj_DMA
  pages) — and a virtio-gpu reset destroys the host-side resources and
  disables the scanout (blank surface). So the one-shot `usr/virtio-gpu`
  probe's pattern is only capturable during the probe's lifetime; the
  persistent capture target is the G-1 resident driver, and any
  compositor's display dies with its Proc until warden restarts it (the
  TAPESTRY crash contract's visible half).

Since G-3 the gate's scanout owner is tapestryd + its resident tapestry-demo client: the `-v` quadrant assert proves the FULL compositor path (private 9P session -> weave share -> Loom presents), and a liveness leg (two dumps 0.6 s apart must differ -- the demo's plasma animates at the FRAME clock) proves the present loop live. FAIL diagnostics grep `tapestryd:|tapestry-demo:|warden:`.

Exit status: 0 on capture (and pattern match under `-v`); nonzero
otherwise. The tool is safe to run repeatedly against a live VM — it
only reads the console surface.

---

## 4. The 9P host share — the hot-reload mechanism

**This is the key mechanism for fast agentic development.**

**Status (read 2026-11-13): not built.** The launcher passes the `virtfs` device
(`tools/run-vm.sh`), but the guest has no virtio-9p transport and nothing mounts `/host`. This
section is the design.

QEMU's `virtfs` exposes a host directory (`./share/`) inside the VM as a 9P filesystem, mounted at `/host` inside Thylacine. The agent writes new binaries to `./share/` on the host; the VM reads them from `/host/` without rebooting.

```
Host (macOS):          ./share/
                            drivers/virtio-blk    ← agent drops new binary here
                            kernel/thylacine.elf  ← new kernel (requires reboot)
                            tests/                ← test scripts and fixtures

VM (Thylacine):        /host/
                            drivers/virtio-blk    ← driver reads and re-execs
                            tests/                ← test runner reads
```

**Hot-reload flow for a userspace driver update:**

```sh
# On host (agent does this):
cargo build --release -p virtio-blk
cp target/aarch64-unknown-thylacine/release/virtio-blk share/drivers/

# In VM (agent sends this over serial/virtio-console):
echo "restart" > /ctl/drivers/virtio-blk
# or: kill old driver process, exec new one from /host/drivers/virtio-blk
```

No reboot required for userspace driver updates. The 9P host share makes the iteration loop — build, deploy, test — fast enough for agentic autonomy.

This integrates with the driver supervisor (`init/driver-supervisor.c`, Phase 3 deliverable per `ROADMAP.md §6.1`): the supervisor watches `/ctl/drivers/<name>` for `restart` writes and orchestrates the kill/exec dance, including handling 9P session re-establishment.

**Kernel updates require reboot:**

```sh
# On host:
make kernel
cp build/kernel/thylacine.elf share/kernel/

# Send reboot command to VM:
echo "reboot" > /ctl/system   # or QEMU monitor: system_reset
# QEMU reloads kernel from -kernel flag; but share is live immediately
```

For kernel development, use QEMU snapshots (§6) to checkpoint known-good states and roll back quickly after a panic.

---

## 5. The agent protocol — structured result convention

When a Claude Code agent sends commands to the VM and reads results, raw terminal output is fragile to parse. The following lightweight convention makes results machine-readable without requiring anything sophisticated from the VM side.

**All test/verification commands inside the VM are wrapped:**

```sh
# In VM, all commands run via:
thylacine_run() {
    local label="$1"; shift
    local output
    output=$("$@" 2>&1)
    local code=$?
    printf '\n===RESULT label=%s code=%d===\n' "$label" "$code"
    printf '%s\n' "$output"
    printf '===END %s===\n' "$label"
}

# Example:
thylacine_run "virtio-blk-read-test" \
    dd if=/dev/vda of=/dev/null bs=4096 count=256
```

**The agent parses for the structured markers:**

```
===RESULT label=virtio-blk-read-test code=0===
256+0 records in
256+0 records out
===END virtio-blk-read-test===
```

Exit code 0 = pass. Non-zero = fail. The label identifies the test. Output between the markers is the test's stdout/stderr.

This convention requires no kernel support — it is pure shell. It is available from the moment **Utopia** boots (Phase 5 exit per `VISION.md §13`). Before Utopia, the agent parses raw UART output for known boot messages and panic strings.

**Pre-Utopia (Phases 1-4): UART pattern matching**

Before the shell exists, the agent looks for:
- Boot success: `"Thylacine boot OK"` printed when init signals `SYS_BOOT_COMPLETE`, after its boot-test asserts pass (the boot banner contract — see §10).
- Kernel panic: `"PANIC:"` prefix, followed by the panic message.
- Phase exit criteria: specific strings printed by test code (e.g. `"TIMER: tick 1000"` for the Phase 1 timer test).

The kernel must print a canonical success banner once init's boot-test asserts pass (via `SYS_BOOT_COMPLETE`; see §10). This is not optional — it is the agent's signal that the boot succeeded.

### 5.1 The arc-gate report line (`joey: ARC-GATES`, #212)

The boot banner is a *whole-boot* verdict, and some gates legitimately do not
run: the DISTRO **D-5** and LINEAGE **L-6c** arc gates need an external Alpine
tarball that is deliberately untracked (it lives only in gitignored
`build/cache/`), so on a fresh clone, in CI, and in any hermetic build they
**soft-skip**. That disposition is correct — a missing input is not a broken
kernel — but until #212 nothing carried it into the exit status, so a tree
whose D-1..D-4 chain had *regressed* exited 0 identically to one where the
whole arc worked. The log held the distinction; the verdict discarded it. An
assertion that never executed is an UNKNOWN, and this one was being reported
as a PASS.

joey therefore emits one structured line, in **every** build shape:

```
joey: ARC-GATES l6c=<state> d5=<state>       # PASS | SKIPPED | KNOWN-BLOCKED | MISSING
joey: ARC-GATES not-built (THYLA_BOOT_PROBES=OFF)
```

`tools/check-arc-gates.sh` reads it (from `build/test-boot.log` by default) and
`tools/test.sh` consumes its exit status on the pass path:

| State | Verdict | Reported as |
|---|---|---|
| `PASS` | ok | counted in `N/2 ran` |
| `SKIPPED` | ok | `; M SKIPPED (external Alpine fixture absent -- NOT a guest result, and NOT coverage)` |
| `KNOWN-BLOCKED` | ok | `; M KNOWN-BLOCKED (deliberately non-fatal -- NOT coverage)` |
| `MISSING` | **FAIL** | the gate was never called, or returned without recording |
| report line absent | **FAIL** | the boot never reached the gates, or the report was removed |
| `not-built` | ok | the `--production` shape (§9's `THYLA_BOOT_PROBES=OFF`) |

Two properties are deliberate. The **producer reports the fact** rather than
the harness inferring a build shape from a missing line — an absence it could
not tell from a deleted gate (the same reason `test.sh` reports
`qemu_alive_at_teardown` instead of letting the SMP gate deduce it, #222). And
`MISSING` is the *default* state of both gates, so an edit that drops a gate
call reddens the boot instead of printing nothing and reading as a pass.

What makes the check sound rather than racy is the **ordering**: joey signals
`SYS_BOOT_COMPLETE` (`joey.c:10145`) long after it prints the report
(`joey.c:9675`), so on any boot where the harness sees the banner at all, the
line is already in the log. There is no window in which a banner-observed boot
can legitimately lack it.

The `not-built` arm is no longer theoretical: #228 restored the lean build, and
a `--production` boot prints it and is read by the checker end to end —

```
joey: ARC-GATES not-built (THYLA_BOOT_PROBES=OFF)
==> arc gates: NOT BUILT (THYLA_BOOT_PROBES=OFF -- the lean production shape; NOT coverage)
```

**What this buys, and what it does not.** It makes a skip a visible, deliberate,
reported state; it does **not** manufacture coverage. With the fixture absent
the arc is still unverified — the report now says so. `THYLA_ARC_GATES=require`
(or `--require`) makes a skip fatal, for the shapes that ship the fixture; the
default stays lenient because a fresh clone has none.

`tools/check-arc-gates.sh --selftest` drives the real checker over synthetic
logs — 32 cases, every arm plus its negatives, across both report families
(§5.2). The load-bearing one is a **pre-#212 log** (both gates PASS in prose,
no report line): it must FAIL, or the check is decorative. Fast; no boots. Also
`make check-arc-gates`.

### 5.2 The clade-gate report line (`joey: CLADE-GATES`, #231/#232)

The same mechanism, same script, for the three **clade** gates — CL-4 (the
on-device toolchain), CL-7b (llvmpipe/GL) and CL-5 (the build storm). They
soft-skip on a pool with no `THYLACINE_BAKE_CLADE` bake, which is most pools.

```
joey: CLADE-GATES cl4=<s> gl=<s> storm=<s>   # PASS | SKIPPED | DECLINED | KNOWN-BLOCKED | MISSING
joey: CLADE-GATES not-built (THYLA_BOOT_PROBES=OFF)
```

**#232 made this line necessary rather than merely nice.** Before it, the lean
image still *ran* the gates and printed their skips, so a deleted call was at
least visible as missing prose. Now the lean image does not compile them at
all — so "no clade output" is the correct state for one build shape and a
dropped gate in the other, and only the report line separates the two.

Two states differ from §5.1. **`FAILED` does not exist**: all three gates are
boot-fatal, so a failure returns from `main()` before the report and is carried
by the absent boot banner instead. And the storm alone has **`DECLINED`** —
`thylacine.nostorm` on the kernel cmdline (`THYLACINE_NOSTORM=1`;
`tools/test-interactive.sh` sets it to skip a multi-minute build). An operator
opting out is a different fact from an unbaked pool, so it gets a different
state rather than a looser shared "skipping" pattern; the checker rejects a
`SKIPPED` claim backed only by the decline prose, and vice versa.

`THYLA_CLADE_GATES=require` (or `--require-clade`) is the separate opt-in, and
deliberately **not** folded into `--require`: the arc gates need an Alpine
tarball, these need a whole clade pool, and a configuration with one rarely has
the other.

---

## 6. QEMU snapshots — the kernel development safety net

Kernel development means frequent panics. Snapshots let the agent checkpoint known-good states and roll back without a full rebuild.

```sh
# Save snapshot (from QEMU monitor, or via QMP):
tools/snapshot.sh save phase1-boot-ok

# Restore and continue:
tools/snapshot.sh restore phase1-boot-ok
```

**Snapshot discipline:**
- Save a snapshot at every phase exit criterion that passes.
- Name snapshots descriptively: `phase1-uart-ok`, `phase2-first-process`, `phase3-virtio-blk-rw`, `phase4-stratum-mounted`, `phase5-utopia-ok`, etc.
- Never overwrite a passing snapshot with a broken state.
- The agent restores the last passing snapshot automatically after N consecutive panics (configurable, default: 3).

Snapshots are stored in `build/snapshots/` and are excluded from git (they are large and machine-specific).

---

## 7. The agentic development model

### 7.1 The crossover point: Utopia

The agentic autonomy model has two distinct phases separated by a hard threshold:

**Before Utopia (Phases 1-4): human-primary, agent-assisted**

The kernel skeleton, process model, and device layer require close human oversight. The feedback loop is slow (boot, observe, reboot), failure modes are catastrophic (kernel panic), and the knowledge required is specialized. The agent implements and tests, but the human reviews every significant architectural decision.

During this phase, the agent's primary job is:
- Implement to spec (`ARCHITECTURE.md` is the spec).
- Run phase exit criteria (`ROADMAP.md`) after each significant change.
- Report results clearly: pass/fail, panic message if applicable, UART output.
- Flag any implementation that requires departing from the spec.
- Never proceed past a panic without human review.

**After Utopia (Phases 5+): agent-primary, human-directed**

Once Utopia boots — a shell prompt exists, commands run, the structured result protocol works — the agent can operate with much greater autonomy:
- Implement a subsystem, deploy via 9P share, run tests, iterate.
- Run audit rounds on trigger surfaces (per `ARCHITECTURE.md §25.4`).
- Harden a driver by fuzzing it from the host side via the 9P session.
- Port a userspace tool (coreutils, bash) and verify it runs correctly.

The human reviews diffs and sets direction. The agent implements, verifies, and iterates. This is the same model that made Stratum's audit loop scalable.

### 7.2 The agentic loop — concrete workflow

```
┌─────────────────────────────────────────────────────────┐
│ 1. Human sets objective (e.g. "implement poll()")       │
└────────────────────┬────────────────────────────────────┘
                     ↓
┌─────────────────────────────────────────────────────────┐
│ 2. Agent reads ARCHITECTURE.md §23.3 (poll spec)        │
│    Checks ROADMAP.md Phase 5 exit criteria              │
│    Reviews existing kernel/spoor.c for readiness hooks   │
│    Confirms specs/poll.tla scaffolded                   │
└────────────────────┬────────────────────────────────────┘
                     ↓
┌─────────────────────────────────────────────────────────┐
│ 3. Agent writes/refines specs/poll.tla                  │
│    TLC clean before code starts                         │
│    Implements kernel/poll.c                             │
│    Writes test in tests/test_poll.c                     │
│    Builds: tools/build.sh kernel                        │
└────────────────────┬────────────────────────────────────┘
                     ↓
┌─────────────────────────────────────────────────────────┐
│ 4. Agent runs: tools/run-vm.sh                          │
│    Observes boot banner (or panic — restore snapshot)   │
│    Sends test command over serial                       │
│    Parses ===RESULT=== markers                          │
└────────────────────┬────────────────────────────────────┘
                     ↓
┌─────────────────────────────────────────────────────────┐
│ 5. Pass → save snapshot, report to human, next task     │
│    Fail → read panic/output, iterate from step 3        │
│    Repeated panic → restore previous snapshot, flag     │
└─────────────────────────────────────────────────────────┘
```

Step 3's spec-first discipline is non-negotiable for invariant-bearing changes per `ROADMAP.md §3.2`. The TLA+ model checker catches design errors at the spec level where they cost minutes, not at runtime where they cost commits.

### 7.3 Audit trigger surfaces

Certain changes require a dedicated soundness audit round before merge — the same principle as Stratum's audit loop. **The authoritative list is in `ARCHITECTURE.md §25.4`** (15 surfaces enumerated). The agent consults that list rather than the partial enumeration here.

The audit cadence:
1. Spawn a soundness-prosecutor agent (general-purpose subagent, `run_in_background: true`, maximum-capability model).
2. Include `memory/audit_rN_closed_list.md` contents as the "already fixed — do not re-report" preamble.
3. Scope the prompt to the changed surface.
4. Tell the agent explicitly to prosecute, not defend.
5. Wait for the completion notification.
6. Trust but verify: validate quoted file:line references.
7. Fix every P0/P1/P2 finding before merge. P3 findings get tracked or closed with explicit justification.

`memory/audit_rN_closed_list.md` is updated cumulatively — each round appends.

### 7.4 TLA+ spec requirement

The full list of nine TLA+ specs gate-tied to phases is in `NOVEL.md` Angle #8 and `ARCHITECTURE.md §25.2`:

| # | Spec | Phase |
|---|---|---|
| 1 | `specs/scheduler.tla` | 2 |
| 2 | `specs/territory.tla` | 2 |
| 3 | `specs/handles.tla` | 2 |
| 4 | `specs/burrow.tla` | 3 |
| 5 | `specs/9p_client.tla` | 4 |
| 6 | `specs/poll.tla` | 5 |
| 7 | `specs/futex.tla` | 5 |
| 8 | `specs/notes.tla` | 5 |
| 9 | `specs/pty.tla` | 5 |

The spec lives in `specs/<subsystem>.tla` (and a `.cfg` for TLC + a `_buggy.cfg` demonstrating the bug counterexample). The spec is the source of truth; the implementation is an implementation of the spec. If the implementation diverges from the spec, the spec wins.

CI runs TLC on every PR touching specified files; failing TLC blocks merge.

`SPEC-TO-CODE.md` per spec maps each TLA+ action to a source location. CI verifies the mapping is current — file must exist, function must exist, line range must match.

---

## 8. Raspberry Pi 5 — second hardware target

**When**: post-v1.0 (v1.1 candidate per `ROADMAP.md §12.1`). Pi 5 work *can* begin in parallel with later v1.0 phases if there's spare capacity, but it is not a v1.0 release deliverable. The reasoning: Phase 6 (Linux compat + network), Phase 7 (hardening + audit + 8-CPU stress + v1.0-rc), and Phase 8 (Halcyon + v1.0 final) are full-effort phases against QEMU `virt`; pulling in Pi 5 hardware bring-up at the same time risks all of them.

**Why Pi 5**:
- GIC-400 interrupt controller: identical to QEMU `virt` — GIC driver transfers directly with no changes.
- PL011 UART: identical to QEMU `virt` — UART driver transfers directly.
- ARM generic timer: identical — timer driver transfers directly.
- VideoCore VII GPU: open Mesa driver (v3d), Raspberry Pi published the spec.
- RP1 south bridge: datasheet published, Linux driver open source.
- Network boot via TFTP: fast iteration loop, no SD card swapping.
- M.2 NVMe HAT available: Stratum on real NVMe, full storage stack validation.
- Price: ~$80-120 for the board + HAT. Cheap enough to dedicate to CI.

**The delta from QEMU `virt` to Pi 5:**

| Component | QEMU `virt` | Pi 5 | Delta |
|---|---|---|---|
| Boot | QEMU `-kernel` direct ELF | U-Boot → kernel8.img | EL2→EL1 drop in `start.S` |
| UART | PL011 @ DTB address | PL011 @ DTB address | None — same driver |
| Interrupts | GIC-400/v3 @ DTB address | GIC-400 @ DTB address | None — same driver |
| Timer | ARM generic timer | ARM generic timer | None — same driver |
| Block storage | VirtIO-blk | NVMe via PCIe | New driver (userspace 9P server) |
| Network | VirtIO-net | RP1 Ethernet | New driver (for TFTP boot) |
| Framebuffer | VirtIO-GPU | VC7 mailbox | New driver (mailbox interface) |
| Display | QEMU SDL window | HDMI via RP1 | Behind mailbox framebuffer |
| Hardening features | `-cpu max` (PAC+MTE+BTI+LSE) | A76 (PAC+LSE; no MTE/BTI) | Runtime fallback per `ARCHITECTURE.md §24` |

The `arch/arm64/rpi5/` layer contains:
- `boot.S`: EL2→EL1 drop sequence. ~30 lines of assembly.
- `mailbox.c`: VideoCore mailbox interface for framebuffer allocation.
- `early_uart.c`: UART init before DTB is parsed (Pi 5 UART base address differs from QEMU; read from DTB after early init).

Everything in `arch/arm64/common/` is shared and untouched.

**Pi 5 network boot setup (one-time):**

```sh
# On macOS (host):
# 1. Configure Pi 5 EEPROM for network boot (one-time, via rpi-eeprom-config)
# 2. Run TFTP server on macOS pointing at tools/netboot/
# 3. tools/netboot/ contains kernel8.img (converted from ELF) + DTB
# 4. On each build: make piboot  → converts ELF, copies to netboot/, Pi picks it up

# Pi 5 boot sequence:
# Power on → EEPROM → DHCP → TFTP fetch kernel8.img + thylacine.dtb → boot
```

After one-time EEPROM setup, the Pi 5 development loop is:
```
make piboot → power-cycle Pi → observe UART output (USB serial cable to Mac)
```

No SD card swapping. Build-to-boot time: ~10 seconds.

**Pi 5 framebuffer driver:**

The QEMU VirtIO-GPU driver and the Pi 5 framebuffer driver expose the same 9P interface at `/dev/fb/`. Halcyon does not change between targets.

Pi 5 framebuffer via VideoCore mailbox:
```
init:
  send mailbox FRAMEBUFFER_ALLOCATE: width=1920, height=1080, depth=32
  receive: physical address, pitch
  map physical address into driver process VA (KObj_Burrow physical)
  expose /dev/fb/ 9P server as normal

/dev/fb/image write:
  memcpy into mapped framebuffer

/dev/fb/ctl "flush":
  ARM64 DC CIVAC cache flush on buffer range
  memory barrier (DSB ST)
  → display updates at next vsync
```

The mailbox interface abstracts the RP1 display controller. The driver does not touch RP1 registers directly for the framebuffer case.

**Pi 5 as a CI machine:**

Once network boot is configured, the Pi 5 can serve as a dedicated hardware CI target:
- Every commit that passes QEMU tests is automatically deployed to the Pi via `tools/netboot/`.
- Pi boots, runs the test suite over its UART serial connection, reports pass/fail.
- Hardware-specific failures (cache coherency, real interrupt timing, DMA alignment) surface here that QEMU's emulation would miss.

---

## 9. Build system

The top-level entry points (thin wrappers around CMake + Cargo per `ARCHITECTURE.md §3`):

```
tools/build.sh kernel       ← cmake + make for kernel ELF (C99, ARM64 cross-compile)
tools/build.sh sysroot      ← build the pouch POSIX sysroot (Phase 6 — POUCH-DESIGN.md)
tools/build.sh userspace    ← cargo build --release --workspace for Rust components
tools/build.sh disk         ← assemble build/disk.img (Stratum volume + initramfs)
tools/build.sh all          ← kernel + sysroot + userspace + disk
tools/build.sh all --production ← the lean V1.0 boot shape (no tests, no boot-test probes)
tools/build.sh piboot       ← convert kernel ELF to kernel8.img for Pi 5 netboot (post-v1.0)
tools/test.sh               ← run-vm.sh + test runner (boots VM, runs test suite, reports)
tools/build.sh clean        ← remove build artifacts
```

A top-level `Makefile` provides `make kernel`, `make all`, `make test`, `make production`, etc. as conventional aliases for the above.

**Gates.** `make smp-gate` (`tools/ci-smp-gate.sh`) multi-boots the SMP soundness matrix (single boots lie). `make idle-gate` (`tools/ci-idle-gate.sh`) boots hvf-headless, settles, and FAILS if the guest spins a core at idle (mean qemu %cpu over a no-core-pegged threshold) — the standing guard against a boot leaving a busy-loop running (e.g. a leaked debug fixture); host-load-robust because host contention can only *deflate* qemu's %cpu, never inflate an idle guest's. `make test-interactive` (`tools/test-interactive.sh`) drives a real PTY console (login + rendered output).

**LS-CI cost and concurrency (the G arc).** `tools/test-interactive.sh` records
per-scenario AND per-attempt wall time, prints a summary sorted by cost, and
writes `build/ls-ci-timings.tsv` (`scenario / attempt / rc / verdict / seconds /
accel`). Two spans are timed: the attempt (just the expect run) and the scenario
TOTAL, which also carries the reap, the settle, and both fixture restores --
overhead a parallel run pays per slot rather than once, so the two numbers are
not interchangeable. The summary closes with a reconciliation line: serially the
sum of scenario totals and the gate wall must be close, and a gap over 60 s is
reported as the instrument missing work rather than left as a silent
discrepancy. Every row carries its accel, because a tcg figure and an hvf figure
are not comparable and calling their difference a regression is the obvious trap.

`LS_CI_JOBS=N` runs N scenarios at once (default 1). What blocked this was not
the scenarios but the FIXTURES: isolation was already per-attempt, yet every
attempt restored the pristine pool into the same `$POOL` path, so two scenarios
could never be in flight. Each scenario now gets a slot under
`build/ls-ci-slots/<name>/` holding its own pool, disk, and QMP socket
(`THYLACINE_POOL_IMG` / `THYLACINE_DISK_IMG` / `THYLACINE_QMP_SOCK`), and
`LS_CI_VNC_BASE` spreads the VNC probe's starting point so concurrent scenarios
do not race each other through its TOCTOU window. Semantics are unchanged: every
scenario still starts from the same pristine snapshot, and a scenario's own
multiple boots still share its pool (`ls-gfx-mode`/`-font`/`-osd-persist` persist
state across boots by design). Concurrency is RAM-bound, not core-bound -- each
VM takes `THYLACINE_MEM_MIB` -- so size N to memory, not to cores; overcommitting
swaps, and a swapping host makes every timeout in the suite marginal.

**Per-scenario accel and the TCG anchor set (G-3).** A scenario picks its accel
in its own `.exp` (`set ::env(THYLACINE_ACCEL) hvf`) — a mechanism 14 gfx
scenarios already used, and the reason LS-CI's cost distribution was bimodal
before anyone measured it: HVF scenarios cost 31–77 s, TCG ones 185–270 s, a
~5x ratio, because per-scenario cost is boot-dominated. 26 of 34 now run HVF.

**Accel is not only a speed knob**, which is what makes this a coverage
decision rather than a tuning one: `run-vm.sh` derives the CPU model *and* the
GIC version from it — `hvf` gives `-cpu host` + GICv2, `tcg` gives `-cpu max` +
GICv3. (Until 2026-11-10 this read "HVF cannot do v3 here at all; its
emulated GICv3 distributor trips an `isv` data-abort assert". The assert was
the guest's: a post-indexed store to `GICD_ICFGR`, which no hypervisor can
emulate. With the kernel's device accesses on `arch/arm64/mmio.h`,
`THYLACINE_ACCEL=hvf THYLACINE_GIC=3` runs the suite green on stock QEMU 10.0.2,
ITS included; GICv2 stays the HVF default the scenario fleet was measured on.)
Every flip therefore moves a scenario off those axes,
and #166 is the standing proof that a scenario can go **inert** under HVF while
still reporting PASS — a green test that quietly stopped testing.

So eight scenarios stay on TCG, and the list is enforced rather than
documented — `LS_CI_TCG_ANCHORS` in the wrapper, which **refuses to run** if an
anchor's `.exp` carries an hvf directive. A coverage rule that depends on
nobody editing the wrong file is not a rule. Four are pinned by necessity
(`freeze-172`/`flood-174` need TCG's serialized vCPU as their *trigger*;
`split173` for a deterministic split; `nora-demo` needs a slow machine, where a
language server takes seconds to end), and three by coverage: `idle-probe`
(the tickless-idle guard is timer/interrupt-shaped, and `make idle-gate`
covers the HVF side), `ls-7` (#70 was a TCG-only watchpoint livelock — moving
it retires that regression's only coverage), and `pty-4` (#162 reproduces only
under TCG gate load, so it is the sole place that open bug can still be seen).
Together they keep GICv3 and `-cpu max` live in every run.

Note that "passes under HVF" was necessary but not sufficient evidence: all 15
steerable TCG scenarios passed a forced-HVF trial, and three of them were kept
on TCG anyway, because the question is what a scenario *covers*, not whether
it goes green.

Two traps this cost, both worth knowing before touching it. **A forked scenario
inherits the EXIT trap**: bash resets *signal* traps in a subshell but still runs
an inherited EXIT trap when that subshell exits, so without re-arming, the first
scenario to finish would run the tree-wide `reap_qemu` and kill every other
scenario's live VM -- #59's cross-tree shootout reproduced inside one tree, and
it would present as "qemu GONE, guest healthy" mid-scenario. Each slot re-arms to
a slot-scoped reaper. **And `disk_restore` MINTS the shared `disk.img.pristine`
when it is missing**, so the parent mints it once before forking; three workers
entering that path together would tear the very twin they then clone from.

**A background gate that dies with `Terminated: 15` (#128).** A long gate run as an agent background task can be stopped by the AGENT HARNESS itself — not by the guest, not by the sibling tree, not by any timeout. The 2026-08 forensics: kills at 41 s..5141 s elapsed with clean runs at 1905 s, no explicit stop call, the CLI process alive throughout, the machine awake, and five instants where BOTH trees' sessions lost their tasks within ~300 ms — a host-global session-management event, correlated with user-idle windows. Attribute a dead task from its completion NOTIFICATION, not from the log (the bash `Terminated: 15` line is identical either way): `killed` / "was stopped" = the harness stopped it — INFRA, the run says NOTHING about the guest, just re-run it; `failed` / "exit code 143" = a real external SIGTERM reached the process — a killer exists, investigate. Group-sizing does not protect (kills land at arbitrary elapsed); attribution + re-run is the mitigation.

### The production boot shape (`--production`, #61)

By default every build is the **dev/CI shape**: the in-kernel test suite is
compiled in and `test_run_all()` runs the whole `g_tests[]` at boot, and joey
(the init) runs its boot-test probe ladder before signalling boot-complete.
That shape is what every gate depends on, but it is NOT what V1.0 ships: the
kernel self-measures a ~525 ms (TCG) / ~1.2 s (HVF) boot-time dominated by the
test suite + the probes (incl. joey's argon2id E2E derivations).

`tools/build.sh --production` (or `make production`) produces the **lean
boot shape**, flipping two CMake options in lockstep:

- `KERNEL_TESTS=OFF` — drops `kernel/test/*.c` from the kernel link and skips
  `test_run_all()` + the boot-stack probe (the banner prints
  `tests: DISABLED (KERNEL_TESTS=OFF production build)`). Kernel flat binary
  929 KiB → 282 KiB.
- `THYLA_BOOT_PROBES=OFF` — compiles joey without its boot-test probe ladder.
  Most **real bringup is unconditional**: stratumd mount → `pivot_root` → `/srv`
  re-graft → corvus spawn → ptyfs → diorama → `SYS_BOOT_COMPLETE` → console
  relinquish → the login getty. The probes (torture/stress/bench, the corvus
  USER_CREATE/AUTH/RECOVER/login E2E ladder, the Clade/Go on-device toolchain
  gates, the whole `/net` probe run) compile out.

  > **The WARDEN is NOT among them, since #230.** It used to be — it entered at
  > 5c as the bind-loop *proof* and stayed in the ladder when netd and tapestryd
  > were hung off it — so the lean image had no drivers, no network and no
  > compositor at all. It is now unconditional, and only the two FIXTURE
  > manifests (`menagerie-probe`, `crash-probe`) are probe-gated, via the
  > `--with-fixtures` argv joey passes only from its ladder. A lean boot now
  > reports `warden: 3 bound, 3 up, 0 gave up, 0 failed` and brings up `/net`,
  > `/dev/tapestry` and the rendered console.

**This shape did not build at all between some earlier chunk and 2026-08-12
(#228)**, because probe blocks were appended after their gate's `#endif` and
called helpers that only exist inside it — joey failed with 11 errors. Nothing
noticed, because nothing builds it: not `tools/test.sh`, not the SMP gate, not
the interactive harness, not any Makefile default. **`tools/check-production.sh`
(no boot) guards it**; `--all` runs the full production build too.

**Since #229 it is no longer a target you have to remember: `tools/test.sh`
builds the lean shape before booting the dev one**, and fails the run if it does
not compile. That is the actual fix for "nothing builds this shape" — a
`make` target guards nothing on the iterations where nobody types it. Since
2026-10-27 the same run also builds and links the `KERNEL_TESTS=OFF` kernel and
one kernel per configuration with the three diagnostic knobs on (`VIV_TRACE`,
`THYLACINE_NO_TICKLESS`, `THYLACINE_PRIVATE_ASYNC_QUALIFICATION`), each
followed by check-decls. It costs 76 s (measured 2026-10-27: joey's two shapes
and the production kernel 22 s, the knob kernels 54 s), uses scratch build dirs, and SKIPS (loudly, as *not* coverage) when
`build/generated` is absent, since a kernel-only iteration legitimately has no
generated headers.

### The probe/production boundary in `joey.c`, and its tripwire (#229)

joey is ~10k lines of which about two thirds is probe ladder, spread over
nineteen `#if THYLA_BOOT_PROBES` regions: **five at file scope** (the helpers)
and **fourteen as statement blocks inside a function** — thirteen in `main()`,
one in `do_corvus_bringup`. (The #229 commit message says "thirteen inside
`main()`"; that was the in-*function* count of the day, off by the
`do_corvus_bringup` one. Recounted at #231 and again at #232, which added the
`main()` region holding the three clade gates.) That scattering
is the shared root of
#228 (a probe block outside its gate), #229 (probe helpers outside every gate)
and #232 (probe-shaped gates running in the ship image) — while editing, the
boundary is invisible.

Two things now hold it:

1. **One region for the helpers.** Every probe-only helper lives in a single
   `#if THYLA_BOOT_PROBES` block below *all* the production helpers. It can be
   one region because the dependency is one-way: probes call production helpers,
   never the reverse. Add a new probe helper inside it.
2. **`-Werror=unused-function` on the joey target.** A helper typed outside the
   region is dead code in the lean image; before #229 the only signal was a
   warning in a log nothing read, and eleven had accumulated. Now the build
   refuses, in both shapes, naming the function.

The second is what actually prevents recurrence, and it is worth being clear
that the first does not: moving the helpers into their own region — or their own
file — does not stop the next person typing a new one wherever they happen to be
editing. **The compiler is the only reader that is always present.** A function
genuinely meant to be uncalled says so with `__attribute__((unused))`.

**What belongs on which side is decided by what the code asserts, not by which
arc wrote it (#232).** The ungated tail of `main()` held four boot-fatal blocks
and they split two ways. The three clade gates exercise an on-device toolchain
the ship image never bakes, so in `--production` they could only ever no-op —
scaffolding, now inside the gate. The fourth opens `/dev/null` and requires it
to `fstat` as a character device: the clade arc found that bug, but the
invariant is the namespace's, every configuration mounts `/dev`, and a failure
there is a broken boot whoever is looking. It ships, reworded off its `CL-4
PROBE` label so a v1.0 log does not read as a boot test. **Provenance is not
category** — an assertion named after the arc that discovered it will keep
getting filed as that arc's scaffolding.

The tripwire is what makes such a move verifiable rather than hopeful. Gating
the three callers turned their definitions probe-only, and *transitively* seven
more — `-Werror=unused-function` named each one until the region held all eight.
Census first (a warning count is a lower bound: a dead callee referenced by a
dead caller is silent), then let the compiler confirm the set was exactly right.

`check-production.sh` verifies the tripwire is *armed* by reading
`-Werror=unused-function` off the flags CMake generated — not off
`usr/joey/CMakeLists.txt`, which is the same source the build reads, so agreeing
with it would only prove the file agrees with itself. Deleting the option makes
the check FAIL rather than quietly pass (verified both ways).

`tools/test.sh` understands the shape as of #228: it reads joey's own
`ARC-GATES not-built` line and reports the **debug-probe hwwatch** check as NOT
APPLICABLE rather than failing it (debug-probe is a probe, so the marker can
never appear). It keys on the build-shape report, never on the absence of the
thing a gate looks for — that absence is also what the corresponding regression
prints, and skipping on it would convert a failure into a skip.

**The G-4 console gate is NOT skipped** — #230 briefly did skip it, on the
reasoning that the lean shape had no compositor, but that was the defect and
not the shape. With the warden unconditional the lean image renders a console
like any other, and the gate runs against it.

**Two QMP monitors (#230).** A QMP chardev in `server,nowait` serves ONE client
at a time, and `tools/qmp-inject-key.py` connects at launch and holds the
monitor for the whole boot (deliberately, #362 — it pays connect+capabilities
before the guest needs it). That is harmless whenever the injector finishes
early, and fatal when its `AWAITING_QMP_KEY` sentinel never comes: the lean
shape does not build that probe, so the G-4 screendump got
`ConnectionRefusedError` and the gate blamed the renderer for a socket it could
not open. `run-vm.sh` therefore opens a second monitor at
`build/qmp-gate.sock` (`THYLACINE_QMP_SOCK2`) and the gate uses that one, so
the two consumers are independent rather than ordering-dependent. The G-4 FAIL
arm now also prints the checker's own numbers instead of guessing at causes.

Measured: the production shape boots to `Thylacine boot OK` in **~21.5 ms**
(TCG) — vs ~525 ms for the dev build. The 500 ms of `VISION.md §4.5` are for the
banner's first line on the UART, which comes earlier; the `boot-time:` line has
both figures. The `Thylacine boot OK` banner + the `EXTINCTION:` prefix (the binding
tooling ABI, §10) are byte-identical in both shapes.

Re-measured at #228 on the first boot the shape had had in a long time, as a
same-host same-accel pair (HVF, guest-reported `boot-ms`): **1244 ms lean vs
11203 ms dev**, a ~9x reduction. Not comparable to the TCG figures above — a
different accelerator, a different tree, and a pool + GOROOT the earlier
measurement did not carry — so it is recorded beside them rather than over
them.

**Caveat — first-login provisioning is a seam.** The dev/CI shape's probe
ladder also mints the bootstrap users (michael/susan/cora) as test fixtures.
`--production` does NOT create them, so a real production deployment boots to
the login getty with an empty user set and needs a first-login
account-provisioning UX (owned by the login/Life-Support line). The production
shape is the build + boot-time deliverable; the deployment UX is separable.

Cross-compilation toolchain (installed on host macOS):
- Kernel + native freestanding userspace: `clang` with `--target=aarch64-none-elf`.
- Pouch POSIX userspace (Phase 6): `clang` with `--target=aarch64-thylacine`
  + `--sysroot=build/sysroot`, via `cmake/Toolchain-aarch64-pouch.cmake`
  (CMake projects) or the `tools/pouch-clang` wrapper (plain-Makefile /
  autotools projects — musl, libsodium, stratumd). See `POUCH-DESIGN.md §9`.
- `lld` as the linker.

`tools/build.sh sysroot` creates `build/sysroot/{include,lib}` and runs a
toolchain self-check; the sysroot is populated by Pouch sub-chunks 2-5
(musl headers + libc.a + CRT). See `docs/phase6-status.md`.

The kernel build uses Clang (not GCC) per `ARCHITECTURE.md §3` for CFI + ARMv8.5 feature support.

---

## 10. The boot banner contract

**This is non-negotiable for the agentic loop to work.**

The kernel must print the following banner during boot:

```
Thylacine vX.Y-dev booting...
  arch: arm64
  cpus: N
  mem:  XXXX MiB
  dtb:  0xADDR
  hardening: MMU+W^X+extinction+KASLR+vectors+IRQ+canaries (unconditional); PAC/BTI/LSE conditional
  features:  PAC,BTI,LSE,CRC32 (CPU-implemented)
  kernel base: 0xADDR (KASLR offset 0xADDR)
Thylacine boot OK
```

The multi-line header is printed by `boot_main()` (`kernel/main.c`) during late bring-up, before it enters the init process (joey). The `hardening:` and `features:` lines are **informational** — the agentic-loop tooling matches only `Thylacine boot OK` and the `EXTINCTION:` prefix (below), so these lines are free to evolve. Since Lazarus W1 (`PORTABILITY.md §4`) the `hardening:` line lists the features that hold on **every** target and marks PAC / BTI / LSE **runtime-conditional** (best-effort on capable silicon; absent on the ARMv8.0 floor), while the `features:` line reports what the running CPU actually implements.

The final line `Thylacine boot OK` is the agent's boot-success signal. Since A-5a (login + session), it is printed by `boot_mark_complete()` when **init signals `SYS_BOOT_COMPLETE`** -- after joey's boot-test asserts pass and just before joey transitions to the persistent session supervisor (it getty-loops `/sbin/login`). The banner no longer rides joey's exit: joey is the long-running init and does not exit on success. It must:
- Appear on a line by itself.
- Appear only after init's boot-test asserts have passed (a pre-completion failure exits joey non-zero before `SYS_BOOT_COMPLETE`, which extincts in `joey_run` -> the banner never prints).
- Not appear if the kernel panicked, or if init failed, before signalling boot-complete.

`SYS_BOOT_COMPLETE` is one-shot and gated on the caller being console-attached (the boot console-trust anchor, joey), so a spawned child cannot emit a premature banner.

A kernel **extinction** (ELE — Extinction Level Event; the thylacine's own fate transposed onto a kernel that has lost the will to continue) must print:

```
EXTINCTION: <message>
  at <file>:<line>          (when registered with extinction_with_addr or richer variants land)
  <register dump>            (P1-F+, when exception infrastructure is in place)
  <PAC mismatch info if applicable>
  <MTE tag mismatch info if applicable>
```

The `EXTINCTION:` prefix is the agent's catastrophic-failure-detection signal. Any output matching `/^EXTINCTION:/` on the UART stream triggers the agent to: record the message, restore the last good snapshot, and report to the human before retrying.

The function is `extinction(const char *msg)` / `extinction_with_addr(const char *msg, uintptr_t addr)` in `kernel/extinction.c` (header `kernel/include/thylacine/extinction.h`). Convenience macro `ASSERT_OR_DIE(expr, msg)` for assert-style checks.

These two strings (the success banner and the EXTINCTION prefix) are part of the kernel ABI with the development tooling. They do not change without updating `tools/run-vm.sh`, `tools/test.sh`, and `CLAUDE.md` in the same commit — and **this section (§10) is the agent-side protocol**, so a change lands here too.

> Until 2026-08-15 this list also named `tools/agent-protocol.md`. That file was planned in Phase 1 and never written (zero git history), so the requirement was unfollowable — and an unfollowable item in a mandatory list teaches the reader that the whole list is advisory, which is a worse failure than the missing file. The protocol lives here; the citation was removed rather than the doc invented (main#244).

---

## 11. Cross-references and where this fits

| Concern | Authority |
|---|---|
| Architectural decisions | `ARCHITECTURE.md` |
| Phase ordering and exit criteria | `ROADMAP.md` |
| Audit-trigger surface enumeration | `ARCHITECTURE.md §25.4` |
| TLA+ spec list and phase mapping | `ARCHITECTURE.md §25.2` + `NOVEL.md §3.8` |
| Hardening invariants | `ARCHITECTURE.md §24` + `VISION.md §8 (I-12, I-16)` |
| Driver model | `ARCHITECTURE.md §13` + `§9.3` + `§18` |
| Stratum coordination | `VISION.md §11` + `ROADMAP.md §7` |
| Utopia milestone definition | `VISION.md §13` + `ARCHITECTURE.md §23` |
| Memory protocol (CLAUDE.md) | `CLAUDE.md` (Phase 4 deliverable) |
| Boot banner ABI | This document, §10 |
| Agent protocol convention | This document, §5 |
| QEMU snapshot discipline | This document, §6 |

This document is supplementary — it doesn't override anything in the other scripture. Where this document and another scripture document disagree, the architectural document wins; this one updates to match.

---

## 12. Revision history

| Date | Change | Reason |
|---|---|---|
| 2026-05-04 | Initial draft (Phase 0 supplementary). | Drafted by Claude Desktop (Sonnet) as the missing tooling spec; threaded into Thylacine scripture with cross-references aligned to `ARCHITECTURE.md` (audit surfaces table, TLA+ spec list, build system commitment, hardening defaults). |

---
id: sub-substrate-machine
type: sub
parent: moc-substrate
title: "The machine — run-vm.sh, the QEMU virt board, and the three accelerators"
code:
  - tools/run-vm.sh
audit: none
guarded-by: []
validated-by: [prose, gate-smp]
locks: []
abis: [abi-boot-banner]
design: ["docs/TOOLING.md", "docs/PORTABILITY.md"]
created: 2026-08-01
updated: 2026-12-26
---
## Purpose

The single canonical QEMU invocation. Every other harness shells out to it,
so the board Thylacine develops against is defined in exactly one file —
"direct `qemu-system-aarch64` invocations diverge and accumulate
inconsistencies" (TOOLING.md §3).

## Contract

- `-machine virt` with the accel-appropriate GIC version; `-smp 4` and
  `-m 2048` by default.
- Boots `thylacine.bin` (the flat image), never the ELF.
- Runs the `qemu-system-aarch64` on PATH, or the one `THYLACINE_QEMU` names.
  That one has to have the same file name (the interactive harness finds its
  guests, to end them, by it) and has to run: the accelerator probes read a
  QEMU that says nothing as one without the accelerator. Its list is read once,
  whole, and then matched: a probe that stopped reading at its match could kill the
  writer and take an accelerator that is there for missing. No device asks for a
  boot ROM (`romfile=` on the PCI NIC), which a QEMU without data files, such
  as the Mac app's, does not have.
- Wires the full device complement: two virtio-blk (pool + scratch disk),
  two NICs (mmio + PCI), keyboard/tablet/mouse, two GPUs, two RNGs, the 9P
  host share, and a QMP control socket.
- Prints `==> qemu: accel=<a> cpu=<c> gic=v<n> smp=<n>` — the line
  downstream harnesses read back rather than re-deriving. Under QEMU 11.1 or
  later with HVF and GICv2 a second line follows,
  `==> qemu: HVF irqchip in userspace for GICv2 (QEMU <M>.<m>)`.
- Every device group is disable-able by env (`THYLACINE_NO_{NET,INPUT,GPU,RNG,QMP,SHARE}`).
  `THYLACINE_NO_RNG=1` (2026-10-26) drops both RNGs: on a CPU without RNDR
  the kernel then has no strong entropy and refuses userspace (vote 18),
  which is the boot `tools/test-fault.sh no_entropy` makes. Like
  `THYLACINE_NO_GPU`, it moves every PCI function after `rng_pci0` up a slot,
  which puts the IRQ-claiming sound function on the NIC's INTx line (slot 5);
  that matters only where INTx is used (`THYLACINE_ITS=off`), and
  `THYLACINE_NO_AUDIO=1` avoids it there.
- `THYLACINE_POOL_BLKDEBUG=<config>` puts QEMU's blkdebug filter under the
  pool drive, so the config's I/O errors (one bad sector, say) reach
  stratumd's virtio-blk driver; run-vm says so when it boots. Pair it with
  `THYLACINE_POOL_IMG` on a copy: the boot writes the pool.

## Mechanism

**The kernel must be loaded as a flat binary, and that is a QEMU
requirement, not a preference.** QEMU's `load_aarch64_image()` detects the
`ARM\x64` magic at offset 0x38 and treats the file as a Linux Image
(`is_linux=1`), which is what makes it load the DTB and pass its address in
`x0`. An ELF load takes the other branch (`is_linux=0`) and **skips the DTB
entirely** — the guest then boots with `x0 = 0` and no hardware view at all.
The ELF exists only for the debugger.

**Each disk has a slot by name** (`bus=virtio-mmio-bus.N`), and the guest hears
which is which on the command line:

| Device | Slot | Claimed by | How it is found |
|---|---|---|---|
| `pool.img` (Stratum) | 31 | the first stratumd | `thylacine.pool-disk=31` |
| `system.img` (Stratum, `readonly=on`) | 8 | the second stratumd | `thylacine.system-disk=8` |
| `disk.img` (scratch) | 0 | `virtio-blk-probe` / `virtio-blk-rw` | the lowest slot with a disk |

A stratumd holds the 4 KiB page that its slot is in, eight slots, from its
start to its end. The three are in three pages, so no claim meets another
([[sub-stratum-bdev]]). `THYLACINE_SYSTEM_IMG` names another system's disk;
without the file the machine has none, and its word is not said. Without a
`bus` QEMU's virt machine gives a virtio-mmio device the highest slot that is
free, in the order of the command line: the network's has 30.

**`-device` ORDER is load-bearing for the PCI functions, for a reason that
is not about slots at all.** qemu-virt's PCI INTx has only four shared
lines, assigned `(slot + pin) % 4`, and `KObj_IRQ` is exclusive per INTID —
so the current IRQ-claiming functions (PCI NIC → netd, GPU → tapestryd,
sound → nocturned) must land on distinct lines. Inserting the relative mouse before
the GPU shifted the GPU one PCI slot onto the NIC's line (intid 35 → 36)
and its `SYS_IRQ_CREATE` failed on exclusivity. The input functions are poll-mode and never claim an IRQ, but they can still
assert configuration interrupts on a shared line. Device ordering therefore
does not provide sound isolation: [[sub-kernel-irqfwd#PCI shared-line boundary]]
is an active integration defect. The function-bound shared INTx/MSI-X design
in `docs/PCI-INTERRUPTS-DESIGN.md` removes that assumption; it is not yet
implemented.

**The G-1 co-page rule is why persistent drivers are on PCI.** QEMU-virt
packs every populated MMIO slot into ONE 4 KiB page (stride 0x200), and
userspace MMIO claims are page-granular and exclusive. So that page belongs
temporally to the transient probes and then permanently to stratumd
(virtio-blk); a second persistent claimant starves the disk — boot-fatal,
measured at G-1. PCI BARs are per-function with no co-residency, so every
resident driver (tapestryd's GPU + keyboard + tablet, netd's NIC) takes a
PCI function while the one-shot kernel-test probes keep the MMIO devices.
Hence the deliberate `gpu0`/`gpu-mmio0` and `kbd-pci0`/`kbd0` pairs.

**The accel matrix is three coherent configurations, not a knob.**

| | accel | `-cpu` | GIC | Why |
|---|---|---|---|---|
| default on Apple Silicon | `hvf` | `host` | v2 | the configuration the HVF scenario fleet was measured on (Lazarus W2). `THYLACINE_GIC=3` works under HVF too since 2026-11-10: the `isv` assert once blamed on QEMU's emulated GICv3 was a post-indexed store in the kernel's own GIC bring-up ([[sub-kernel-gic]]). QEMU 11.1+ offers v2 only with its userspace irqchip, which the launcher asks for (`-accel hvf,kernel-irqchip=off`) -- see below |
| Linux on ARM silicon | `kvm` | `host` | `host` | the guest GIC is the in-kernel one matching the actual silicon |
| fallback / compat | `tcg` | `max` | v3 | full ISA incl. RNDR; v3 is QEMU-virt's modern default |

**QEMU 11.1 changed HVF's irqchip default.** It puts the GIC in the host
kernel (Apple's vGIC, GICv3 only) and refuses a GICv2 machine there ("HVF does
not support GICv2 emulation"). The userspace irqchip still offers v2, and only
the `-accel` spelling can ask for it, which cannot be combined with the
machine's `accel=`. So under HVF with GICv2 the launcher asks `qemu-system-aarch64
--version` just before the exec -- after every refusal, so a refused launch never
runs QEMU -- and on 11.1 or later passes `-accel hvf,kernel-irqchip=off` and drops
`accel=` from `-machine`; older QEMU keeps the old line byte for byte (operator
vote 155, 2026-11-19). The GICv3 in-kernel arm was tried on 11.1.3 with main's
kernel, which does not carry the GIC bring-up fix of 2026-11-10 (the `isv`
assert on QEMU's own GICv3 was the kernel's post-indexed store,
[[sub-kernel-gic]]): that boot asserted `isv` in QEMU's `hvf_handle_exception`.
A kernel with the fix boots there: on 2026-11-10 (m3) a GICv3 machine on
11.1.3's in-kernel GIC ran the MSI tests green over its v2m frame.

**The third row's GIC entry is a different *kind* of choice from the other
two.** Both emulated arms name a version; the hardware arm names *the host's*,
delegating the question to the silicon rather than answering it. That works
because the guest autodetects version 2 versus 3 from the device tree anyway, so
neither an emulated pin nor a hardware passthrough is baked into the kernel.

A consequence of that delegation shows up in the announce line, which prints the
GIC field with a literal `v` prefix and therefore reads `gic=vhost` on the
hardware arm. Checked rather than assumed: **no consumer parses that field** —
every downstream reader extracts the accel token alone — so it is cosmetic. The
contract above is accurate that harnesses read this line back, and imprecise
about which part.

Auto-detection probes the host (`kern.hv_support`) AND the qemu build, so
the launcher still works on a non-Apple box. The kernel autodetects v2-vs-v3
from the DTB, so neither choice is baked into the guest. Under HVF the guest
sees Apple cores, which have LSE+PAC+BTI but **not** FEAT_RNG/RNDR — which
is precisely why the kernel CSPRNG seeds from virtio-rng (Lazarus W3): one
software path on every target. An HVF boot without it refuses userspace
(vote 18, [[sub-kernel-boot-sequence]]).

**The `nowatchpoint` token, and why its ABSENCE is the safe default.** QEMU
TCG programs `DBGWVR`/`DBGWCR` but never raises EC 0x34; a guest thread that
touches a watched page then spins inside the emulator's retry of that one
instruction, takes no timer IRQ, never reaches the EL0-return tail, and
therefore **cannot be killed** — under TCG's round-robin that wedged vCPU
starves the guest and the boot never finishes. The kernel is correct (the
same encoding fires on real silicon under HVF), so the only safe move is to
not arm a watchpoint on that substrate. It is advertised by appending
`thylacine.nowatchpoint` to `/chosen/bootargs`, which the guest reads back
through the `/hw` FDT mount — **no kernel cmdline parser required**. The
polarity is the design: absence means "watchpoints work", so every
substrate that is not TCG keeps the hard assertion, and `test.sh` enforces
the fire on any accel that can deliver it. A new substrate cannot silently
inherit the exemption.

**That polarity has since been tested by a real event rather than argued.** A
third accelerator arrived — hardware virtualization on ARM silicon — and did not
inherit the exemption, because the exemption is keyed to the one substrate that
needs it rather than to a list of substrates that do not. The default held
without anyone revisiting it, which is the whole return on choosing absence as
the safe state.

**The token array is appended to, never assigned, and the comment says why.** A
second boot token arrived later, and had the array been rebuilt rather than
extended, that arrival would have silently dropped the watchpoint token and
re-wedged the original defect under emulation. Nothing would have failed
loudly — the guest would simply have started arming watchpoints again on the
substrate that cannot deliver them.

**A second thing arriving is how the first thing gets silently voided**, and it
is worth noting the defence was written *before* the second token existed. That
is unusual: most instances of this class in the tree are recorded after the
collision.

**The second token opts a boot out of the build storm, and the reasoning is
about matched budgets rather than about the storm.** The compile-heavy pre-login
gate costs most of five minutes per boot under emulation, against an interactive
harness's five-minute login budget — so a disk image minted for the compiler gate
made every interactive scenario fail by timeout **with a completely healthy
guest**. Opting out *removes* the mismatch rather than detecting it, which is
what lets one image serve both gates.

The proof is not weakened, and the argument for that is the part worth keeping:
the storm still runs unconditionally on the ordinary boot, which is where the
charter it proves is actually tested. It merely stops being repeated dozens of
times by a harness that is not testing it. **Coverage is about the claim being
exercised somewhere, not about it being exercised everywhere** — and a gate that
re-runs an unrelated proof on every scenario is paying for it in the budget of
the thing it *is* testing.

The opt-out is compared against the string `1` rather than tested for
non-emptiness, because the obvious emptiness test is true for the string `0` —
so the documented way to turn the feature off would have been inert on arrival.

**The vnc display drops the MMIO GPU.** A display backend binds QemuConsole
0, and `gpu-mmio0` (probe-only, driverless in a resident boot) would squat
it — the VNC client must land on `gpu0`'s head. `cocoa` keeps the canonical
device set because its View menu switches consoles interactively.

**The launcher declares what it attached, one word per instance (vote 17,
2026-10-22).** QEMU's virt machine always has thirty-two virtio-mmio slots and
an empty one reads DeviceID 0, and a PCI scan or a DTB read can miss a device
the same way, so the guest cannot tell a device that was never attached from
one it failed to see -- only the launcher knows. Just before `exec`, the script
walks every `-device` and `-virtfs` argument it is about to pass (the extra
arguments, the two rng devices and the host share included; the long `--`
forms and a leading `driver=` too) and appends one bootargs word per device.
It refuses, before QEMU starts, extra arguments that would attach a device any
other way -- `-drive` without `if=none` or `if=pflash`, `-hd[a-d]`, `-cdrom`,
`-nic` and `-net` other than `none`, a JSON `-device`, or one whose driver
follows another key -- since it could not declare what they attach. The
words: `thylacine.virtio-<kind>` for a virtio-mmio device and
`thylacine.virtio-pci-<kind>` for a virtio PCI function, the kind naming the
virtio DeviceID rather than the model (keyboard, mouse, tablet, multitouch and
input-host are `input`; gpu-gl and gpu-rutabaga are `gpu`; a `-transitional`
suffix is dropped), and `thylacine.virtio-pci-9p` for the `-virtfs` share.
Then `thylacine.smp` for more than one CPU, and `thylacine.msi` when the
launcher knows the machine has an MSI controller: GICv2 always carries a v2m
frame, and GICv3 under TCG an ITS unless `its=off`. Under hvf with `its=auto`
a GICv3 machine has one either way (since 2026-11-10): QEMU's own GICv3 brings
the ITS, and Apple's in-kernel one, which QEMU 11.1 uses and which has no ITS,
makes the machine add the v2m frame. Under KVM, and under hvf with `its=on`,
the ITS depends on the host, which the launcher cannot see, so nothing is
declared. `--no-share` now drops the share: it used to empty an
array the default then refilled, so every boot that passed it, `tools/test.sh`'s
included, carried the 9P function anyway. The words are derived from the arguments, not
written beside them, so dropping a device -- `THYLACINE_NO_NET=1`, a missing
`disk.img`, the vnc display's dropped MMIO GPU -- drops its word with it. The
kernel tests FAIL on what is declared and absent, and on what is present and
undeclared, and count a skip on what is undeclared and absent
([[sub-substrate-kernel-suite]]); `tools/test.sh` mirrors the same rules from
its own environment ([[sub-substrate-gates]]). Every other token is appended
before the walk, so a userspace reader with a short buffer (aurora and
debug-probe read 256 bytes) still finds its own word where it was. Some of
those are test levers. `THYLACINE_TEST_LATCH_DEAD=1` appends
`thylacine.test-latch-dead`, which a test-mode tapestryd reads to arm the GPU
broker's dead-engine latch ([[sub-lictor]]; the gate is
`tools/interactive/ls-gpu-dead.exp`). `THYLACINE_TEST_LATCH_CHAINED=1` appends
`thylacine.test-latch-chained`, which has the broker make the next two trusted
takeovers wait twice in series (`tools/interactive/ls-graphical-sak-chained.exp`).
`THYLACINE_TEST_LATCH_RESTORE=1` appends `thylacine.test-latch-restore`, which has the
broker refuse the next trusted episode's rebind of the compositor's frame
(`tools/interactive/ls-graphical-sak-blank.exp`). `THYLACINE_TEST_GPU_SEVER=1` appends
`thylacine.test-gpu-sever`, which has a test-mode tapestryd lose its own transport to
the broker at the create of a 61x53 surface, so its GPU client latches failed
(`tools/interactive/ls-gpu-sever.exp`); `=boot` also appends `thylacine.test-boot-sever`, which
has a probes build's joey make that create just before its boot check of the compositor
(`tools/interactive/ls-gpu-sever-boot.exp`); `=away` appends `thylacine.test-boot-away` as well,
which has joey then make no check, so the console renderer starts with no compositor there
(`tools/interactive/ls-gpu-sever-away.exp`); `=late` appends `thylacine.test-gap-late` to the
first word, which has a test-mode Lictor see every command between two compositors answered
past its deadline (`tools/interactive/ls-gpu-gap-late.exp`).
`THYLACINE_TEST_SET_ASIDE=1` appends `thylacine.test-set-aside`, which has a test-mode
Lictor take one free of its first retire as refused
(`tools/interactive/ls-gpu-set-aside.exp`).
`THYLACINE_TEST_CARD_LOSS_AFTER=N` appends `thylacine.test-card-loss-after=N`, which has a
test-mode Lictor with no card's notice make itself one and end it N seconds behind its start
(`tools/interactive/ls-gfx-card-lost.exp`, `ls-gfx-console-card-lost.exp`, `ls-graphical-sak-card-lost.exp`; [[sub-lictor]]).
`THYLACINE_TEST_DEAF_INPUT=1` appends `thylacine.test-deaf-input`, which has a test-mode
Lictor switch off the interrupts of its input devices
(`tools/interactive/ls-graphical-keys-deaf.exp`).

`THYLACINE_TEST_NET_AWAY=1` appends `thylacine.test-net-away`, which has a probes build's joey
kill netd just before it opens `/srv/net` (`tools/interactive/net-again-boot.exp`).
`THYLACINE_TEST_STALL_FOR=1` appends `thylacine.test-stall-for`, which allows
`warp-prove stall MS` to have a test-mode Lictor stall its engine for that long
(`tools/interactive/ls-gpu-stall.exp`, `ls-halcyon-session-stall.exp`).
`THYLACINE_TEST_BRINGUP_DEATH=1` appends `thylacine.test-bringup-death`, which has a
test-mode tapestryd end before it serves while the device offers Vulkan
(`tools/warp/warp-pair-restart.exp`).
`THYLACINE_TEST_EPISODE_DEATH=1` appends `thylacine.test-episode-death`, which has a
test-mode tapestryd end in the boot's first trusted episode
(`tools/interactive/ls-graphical-sak-client-death.exp`).
`THYLACINE_TEST_SEAT_START=1` appends
`thylacine.test-seat-start`, which holds a test-mode halcyond at each window of
session start a chord can land in and has tapestryd refuse the first Reserve
(`tools/interactive/ls-graphical-sak-start.exp`). `THYLACINE_TEST_SEAT_UNREAD=1` appends
`thylacine.test-seat-unread`, which fails the same owner with its first Join unread
(`tools/interactive/ls-graphical-sak-unread.exp`).

## Data structures

None. The script's state is bash arrays expanded with the
`${arr[@]+"${arr[@]}"}` idiom, which is required for empty-array expansion
under `set -u`.

## Concurrency

One VM per invocation. Concurrency lives in the callers: two worktrees can
run VMs simultaneously, which is why every reap in this area must be scoped
to its own build dir ([[sub-substrate-interactive]], #59).

## Invariants enforced

None of §28 — this is host tooling. It does however *establish the
conditions* several kernel invariants are verified under: I-5's hardware
exclusivity is what the INTx ordering rule serves, and the GICv2 selection
is what makes the I-18 IPI path reachable under HVF at all.

## Error paths

Missing `thylacine.bin` → refuse with a build hint. Unknown
`THYLACINE_DISPLAY`, or a `THYLACINE_POOL_BLKDEBUG` that names no file, exits 2.
A missing pool/disk/ramfs is a *soft* absence:
the flag group is simply omitted and the guest degrades (no
`/srv/stratum-fs`), which is why run-vm announces which pool it is booting.

## Performance

HVF boots far faster than TCG; the 90 s default timeout in `test.sh` is
sized for the slower TCG compat run. Idle cost under HVF was the subject of
#299/#890 (the tickless work) — a never-stopped tick showed 332% idle.

**QEMU 10.x's HVF will not sleep a short WFI** (measured 2026-11-18/19,
work/nov03-mm1/ih5 and qab). `hvf_wfi` in 10.0.2 (QEMU's ARM HVF backend)
returns at once when the guest's virtual timer is due in under 2 ms, so the
guest idle loop re-parks and re-traps until each deadline it is awake near:
on the ci image ~19-30k early WFI exits a second, 98% of them near a deadline,
1.5% real IRQs. That was most of the ci image's 8-13% idle floor; the 4 ms
tickless backstop, Lictor's 100 Hz loop and the 4 ms input poll set how often
a CPU is awake near a deadline (switching all three off: 9.4% -> 1.8%). QEMU
11.1 halts the vCPU and wakes it with a host timer at the deadline: the same
image idles at 4.9% against 13.4% on 10.0.2, alternated in one lease, with
early exits down from ~307k to ~1.8k per 10 s.

## Prosecution

- The two-scan-direction pool/disk split depends on QEMU's reverse-order
  slot assignment. A QEMU change here silently swaps which device stratumd
  mounts.
- Any new `-device` inserted before `gpu_flags` re-shuffles PCI slots and
  can collide two IRQ-claiming functions onto one INTx line. Add at the end.
- A new accel or board must either deliver EL0 watchpoints or set
  `thylacine.nowatchpoint`; inheriting the exemption by accident is the
  failure the absence-default is designed to prevent.
- `-cpu host` under HVF means the gate's CPU is the *dev machine's* CPU —
  LSE is present, so this path is structurally blind to an ARMv8.0 floor
  regression. That is [[gate-v80-floor]]'s job. **The hardware-virtualization arm
  inherits the same blindness for the same reason**, and adds a second: its GIC
  is whatever the silicon has, so a version-specific defect is only exercised on
  whatever board happens to be in the loop.
- **The boot-token array must keep being appended to.** Rebuilding it drops
  whichever token was added first, silently, and the guest resumes the behaviour
  the dropped token exists to prevent.
- **A new accelerator must be reasoned about against the watchpoint exemption
  explicitly**, even though the absence-default means doing nothing is usually
  right. Doing nothing is right *because* the exemption is keyed to the one
  substrate that needs it; a future token keyed to a list of substrates that do
  not would invert that.

## Seams

[[seam-70-tcg-watchpoint]] · [[seam-791-smp1-joey]].

## Caveats

- **The Mac app's display is two modes on one backend** (2026-11-11).
  `THYLACINE_DISPLAY=dbus` and `=app` both run `-display dbus,p2p=on` (no GL)
  and drop `gpu-mmio0`, so gpu0 is console 0: the console a D-Bus client
  registers its listener on. `dbus` is testing-hybrid (serial live, no token);
  `app` emits `thylacine.display=gpu`. QEMU opens no window in either. A
  client attaches by handing one end of a socket pair over QMP (`getfd`, then
  `add_client` with protocol `@dbus-display`); the scanout stays the guest's
  2D resource, so QMP `screendump` reads the picture the client is given.
  `gpu-headless` with a `-display` in `THYLACINE_QEMU_EXTRA` is not a
  substitute: it keeps `gpu-mmio0`, which takes console 0. The modes need a
  QEMU built with the D-Bus display (`--enable-dbus-display`). The Mac app
  keeps the monitor it attaches through for as long as it runs, and a monitor
  serves one client at a time: it is attached to `build/qmp-gate.sock`, and
  the tools' default, `build/qmp.sock`, stays theirs ([[sub-macrunner-app]]).
  The app's own machine is not started by this script, and is held to it by a
  test ([[sub-mac-app-machine]]): a device or an option that changes here for
  `app` changes there.
- **`app` alone binds the tablet to the display** (2026-11-12):
  `virtio-tablet-pci,...,display=gpu0,head=0`, declared after gpu0 because a
  bind to a display that does not exist yet fails without a word. In that
  posture gpu0 is one PCI slot lower than in the others and the tablet one
  higher (NIC 1, keyboard 2, gpu0 3, tablet 4); the NIC, the sound card and
  the GPU stay on three INTx lines. The Mac app addresses its pointer events
  to gpu0, and a console's own device takes all of an event, the place and
  the button as one report ([[sub-macrunner-app]]). No other posture may
  bind it: an unaddressed QMP `abs` finds no handler on a machine whose
  tablet is bound to a display, and the gates inject unaddressed. With the
  tablet bound to nothing, as everywhere else, an unaddressed `abs` goes to
  the tablet and a `btn` to the pointer device whose driver came up last,
  the mouse: a gate's injected click arrives as a place on one device and a
  button on the other, and a console's pointer mode
  (`qemu_input_is_absolute`, which the cocoa, VNC and D-Bus displays go by)
  is the mouse's, relative. Measured with no guest on QEMU 10.0.2 and
  11.1.3; cocoa itself has not been measured. Read that way the cocoa window
  of the `gpu` posture turns relative once the guest's mouse is up
  (`ui/cocoa.m` asks `qemu_input_is_absolute` of its console), and holds the
  Mac's pointer from that moment if the pointer is in the window already
  (`notifyMouseModeChange`, for the grab it took at `mouseEntered`), or
  else from the next click in the window (`mouseUp`); nobody has looked at
  one for it (OPEN-BUGS 2026-11-12T10:47Z).
  `dbus`'s tablet is bound to nothing too: a run that tries the Mac app's
  pointer uses `app`.
- **Under cocoa, the guest's Super is the Mac's Cmd, and macOS takes some Cmd
  combos first** (2026-09-16, operator-found): Cmd+Tab (the app switcher),
  Cmd+H (Hide -- Halcyon's split), Cmd+Shift+Q (Log Out -- Halcyon's close).
  `run-vm.sh` therefore adds `full-grab=on` to the cocoa display by default,
  handing every key to the guest while its window has focus; macOS asks once
  for Accessibility permission for QEMU, and `THYLACINE_FULL_GRAB=0` opts out.
  Chosen by the operator over moving the chord plane off Super. Verified
  present in QEMU 10.0.2; not yet re-verified on 11.1.
- **QEMU 11.1.3 is verified headless only** (2026-11-19, a private copy, vote
  150): idle, ls-gfx-throttle/quake/dosbox-input, ls-gpu-dead, ls-gfx,
  ls-graphical-sak/-recover/-keys-overrun and tools/test.sh 2520/2520 pass.
  The cocoa display, ls-gfx-chords and the virgl lanes have not run on it.
- Halcyon supplies its native pointer through Lictor. Cocoa's forced host
  pointer is off by default; `THYLACINE_SHOW_CURSOR=1` remains an explicit
  diagnostic override for older images. `THYLACINE_DISPLAY=vnc-unix` with
  `THYLACINE_VNC_SOCKET` provides a private capture socket, selecting gpu0 as
  the displayed device. `vnc_capture.py --cursor-at X Y` captures the actual
  AlphaCursor plane and records its hotspot/visible pixels beside the image.
  Its position must come from the guest's `cursor` ctl line: QEMU VNC supplies
  pixels but does not publish cursor position. Raw screendumps alone do not
  prove a cursor plane was displayed.

- `--snapshot` is parsed but unimplemented: it prints "not yet implemented"
  and continues. TOOLING.md §6 describes the snapshot workflow as a
  Phase-5+ deliverable; the flag is a placeholder, not a feature.
- The header comment still describes P1-A ("kernel boots, prints banner,
  hangs. No disk image yet... uncomment as the corresponding subsystems
  land") and predicts graphical flags "at Phase 8". Both landed long ago and
  the flags below the comment are live — read the code, not the preamble.
- The pool-size line is a *coarse tell* (64M bootstrap / 2560M goroot /
  3072M clade / 5120M both), explicitly **not** a verification. The
  verification is at the bake chokepoint ([[sub-substrate-build]], #101).

## Provenance

[[chg-2026-08-01-substrate-sweep]] records the sweep;
[[chg-2026-08-16-machine-third-accel]] the hardware-virtualization arm and the
two boot tokens. The board accreted
across the whole project; the load-bearing corrections are noted inline
above (G-1 co-page, the INTx ordering, Lazarus W2/W3, task #70).


## PCI interrupt verification controls

`THYLACINE_ITS=auto|on|off` preserves QEMU's default unless explicitly set.
GICv3 with ITS disabled is the controller-absence fixture for automatic shared
INTx fallback. The boot command reports the actual ITS selection.
`THYLACINE_PCI_LAYOUT=default|shared-a|shared-b` optionally places resident
network/GPU/sound functions at slots 9/13/17 or 17/9/13. All three share INTA's
wire while the two permutations exercise BDF-derived authority independent of
device ordering. Production defaults are unchanged.

## Explicit modern MMIO transport

run-vm.sh pins `-global virtio-mmio.force-legacy=false` on every host. The guest
MMIO drivers require transport version 2; QEMU's distributor defaults need not
match that requirement. On Linux/KVM an unchanged production image with a real
pool failed backend initialization at version 1 (STM_EBACKEND); the modern
property made the same image boot. The native readiness scenario then passed.
This selects the supported emulated device contract and changes no guest driver
or bare-metal hardware discovery. HI1-R2 in the interaction status owns evidence.

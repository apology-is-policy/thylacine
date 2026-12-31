# DISPLAY-MODES.md — the per-deployment display authority

**Binding scripture (aux, 2026-08-25; operator-ratified).** This document
defines how Thylacine decides *which display is primary* per deployment, and the
consequences that flow from that choice: which console owns the terminal
geometry, which console is silenced, and where a program reads its terminal
width. It is the design that resolves the ut line-wrap/winsize question
(`docs/reference/92-utopia-line-editor.md`; the render mechanism landed dormant
at `0a7e4c18`) and it governs any future console/display/Halcyon work.

Cross-refs: `ARCHITECTURE.md §23.5.3` (the #55 console winsize contract),
`TRUSTED-PATH.md §7` (the medium-aware trusted sink — "the medium is a DTB boot
fact"), `AURORA.md` (the framebuffer console renderer),
`memory/project_deployment_modes.md`.

---

## 1. Thesis: one primary display per deployment

Thylacine's `/dev/cons` can drive two output media at once — the serial UART and
aurora's framebuffer (aurora is a *renderer* for the same kernel console, not a
separate console). Historically this created an ambiguity: a single global
`/dev/winsize` held aurora's framebuffer grid (128x36) even under headless
`-nographic`, so a serial ut read the *framebuffer's* virtual size, not the
serial terminal's — and both aurora and the serial terminal answer a CPR
(`ESC[6n`) width query, so "ask the terminal" raced.

The resolving insight (operator, 2026-08-25): **the serial console and the
graphical display are not two simultaneous views fighting over geometry — they
are mutually-exclusive PRIMARY displays selected at launch.** Each deployment
picks exactly one primary; the others are silent or emergency-only. With one
primary, there is exactly one terminal that answers a CPR, so a program can just
ASK and get the right width every time.

## 2. The deployment modes

| # | Mode | Primary display | Others |
|---|---|---|---|
| 1 | **Pure virtual console** — ships with QEMU; `thylacine` boots HVF straight into the host PTY | host PTY (serial) | no GPU stack |
| 1a | **Virtual + virtual GPU** — opt into the virtual GPU for graphical apps + Halcyon | aurora framebuffer | serial SILENT (1b) |
| 2 | **Bare-metal desktop (Pi)** — fully graphical Aurora/Halcyon | aurora / Halcyon | UART = emergency IO; SSH |
| 3 | **Headless server (Pi, no display)** — SSH up | the SSH pts | local console silent |

Full statements: `memory/project_deployment_modes.md`.

## 3. The mechanism

Four moving parts, each riding an existing seam (file:line anchors from the
boot/console/display architecture map, aux 2026-08-25):

### 3.1 The display-mode signal — a boot arg

The kernel has **no command-line parser**; boot flags travel as DTB
`/chosen/bootargs` and are read by userspace through the `/hw` FDT mount via
`bootarg_has(needle, nlen)` (`usr/joey/joey.c:3625`; the Rust twin
`usr/debug-probe/src/main.rs:127`). `run-vm.sh` composes `-append` tokens
(`tools/run-vm.sh:481-494`; existing tokens `thylacine.nowatchpoint`,
`thylacine.nostorm`). The new token is **`thylacine.display=<console|gpu>`**,
read the same way. Absence of the token means the **default** (testing /
back-compat) posture.

### 3.2 Console mode (1) — drop the GPU, serial is primary

Console mode is realized by **not attaching the virtio-gpu device** — the
existing `THYLACINE_NO_GPU` path. With no GPU function, the warden finds no
`virtio-pci:16` (`usr/warden/src/main.rs:108-120`) → no tapestryd → no
`/srv/tapestry` → **joey already skips aurora** (`usr/joey/joey.c:10367-10437`,
the `if (tap_root >= 0)` gate), and aurora would `exit(1)` anyway at
`Surface::fullscreen()` with no display. So no code change is needed to make the
console lean — only the launcher wiring:

- `run-vm.sh`: `THYLACINE_DISPLAY=console` drops the GPU device **and** appends
  `thylacine.display=console`.
- The shipping `thylacine` launcher (mode 1) sets console mode explicitly.

Result: `/dev/winsize` stays `winsize 0 0`, the serial UART is the sole console,
and ut's CPR (§3.4) is answered by the host terminal alone.

### 3.3 GPU mode (1a/2) — aurora primary, serial silenced (1b)

GPU present + `thylacine.display=gpu` → tapestryd + aurora run (the existing
path), aurora owns `/dev/winsize` + answers CPR, and **1b silences the EL0
serial output** so the framebuffer is the sole view and the sole CPR answerer.

**1b uses the seam the kernel already names** (`kernel/cons.c:207-210`): "the
selector will gate `uart_putc`, not the tap." The write path
`cons_emit_bulk`/`cons_emit_bulk_wait` keeps the two sinks cleanly separable:
the echo emit taps aurora's `cons_drain` mirror first and then pushes to the
UART TX ring, and the process write pushes first and taps what went out once,
after its pushes (`dec-2026-10-05-console-mirror-tap-order`). 1b gates the **UART-sink half**
(`cons_tx_push_bulk` / `uart_putc`) on a `serial_silent` flag in the cons state,
leaving `cons_drain_tap_bulk` untouched so aurora keeps rendering. Emergency IO
(mode 2's UART) is the un-silenced kernel path (extinction dumps, the trusted
sink) — 1b silences **EL0 program output only**, never the kernel's own
diagnostics.

The flag is set by **aurora**: on startup, when aurora reads
`thylacine.display=gpu` from `/hw/chosen/bootargs`, it issues a new consctl verb
(aurora already holds `/dev/consctl`, `usr/aurora/src/main.rs:367`) that sets
`serial_silent`. Under the **default** posture (no `thylacine.display=gpu`
token) aurora does NOT silence — so the test harness, which runs GPU + aurora
under `-nographic` but drives the serial for the non-gfx scenarios, keeps its
serial output.

### 3.4 ut width — the §23.5.3 client rule, made pts-aware

ARCH §23.5.3 already states the deterministic client rule: **"read
`/dev/winsize`; if `0 0`, CPR."** The deployment-mode model is exactly what
makes that rule correct, because it makes `/dev/winsize` reflect the *primary*:

- **On the direct console.** Console mode has no aurora, so `/dev/winsize` is
  `0 0` → ut falls to the CPR probe (`ESC[s ESC[9999;9999H ESC[6n ESC[u`), which
  the host PTY (the sole answerer, no aurora competing) answers. GPU mode has
  aurora, so `/dev/winsize` is the framebuffer grid → ut uses it directly, and
  ut IS on that framebuffer, so the grid is its real width — **no CPR emitted**,
  so no probe cost and no two-answerer race.
- **On a pts (SSH/tmux, mode 3).** `/dev/winsize` is the *console* leaf, not the
  pts's geometry — so a pts ut instead reads its **own** pts winsize from the
  `/dev/pts/<n>ctl` it already opens (`repl.rs:184`; ptyfs renders
  `... winsize <cols> <rows>` in the ctl). No CPR round-trip; tmux/ssh set the
  pts winsize via TIOCSWINSZ→ptyfs.

ut reads the file again after every command and on a `tty:winch` at the prompt. A
winch goes to the foreground group, so the one that came under a command was not
ut's to see, or was dropped with the notes it drained afterwards.

The reply consumption is already built: the line editor's CSI parser recognizes
`ESC[<rows>;<cols>R` → `set_cols` (landed dormant at `0a7e4c18`). A terminal that
never answers (a dumb pipe) leaves cols `None` → the byte-identical no-wrap
fallback. CPR-*always* was considered and rejected: it emits a needless probe in
GPU mode where `/dev/winsize` is authoritative, and it revives the two-answerer
race in the testing-hybrid posture (aurora's in-guest reply vs the serial
round-trip); reading `/dev/winsize` first sidesteps both.

### 3.5 The log is not the console (vote M134, 2026-12-25)

Two kinds of text come from programs. What a program writes to its console descriptors is for the
person in front of it. What it says through `SYS_PUTS` (`t_putstr`) is about itself: that a driver is
bound, that a login reached the console's modes, why a home did not open. That is the log. Since #76
both went to both media, and on a graphical console the log came up between the words of whoever
used it: on the first start a line of the compositor's tore the name that was being typed.

With `thylacine.display=gpu` and aurora as the console's renderer the log goes to the serial line alone.
A serial line is a log there: the Mac app keeps it in `console.log`, a board has it on its UART. In every
other posture nothing changes, and the log is on both. halcyond as the console's renderer
(`/lib/halcyon/renderer`) asks neither for this nor for the silence of section 3.3, so it is such a posture.

- **aurora asks** with a second consctl verb, `logserial <0|1>`, next to `serialsilent` and open to a
  renderer for the same reason: it routes output and gives no authority. It asks before it opens the
  drain, so no line comes on the screen while it starts. `serialsilent` has to wait for the first
  picture, because the console's output would have no medium; the log always has one. The word ends
  when the drain closes, like `serialsilent`.
- **The kernel** sends what comes through `cons_log_write` to the serial line and not to the drain, also
  while the line is silenced for everybody else. It ends the log's lines with CR LF whatever the
  console's modes are: they are the screen's.
- **The power button's driver is the one program whose log is on both.** Its lines are for the person in
  front of the screen: that saving failed, and that another press switches the machine off without it
  (`POWER-DESIGN.md` section 5). It has no console descriptor and is to have none. The Mac app reads the
  same lines from the serial line. The kernel knows it by `PROC_FLAG_POWER_KEEPER`, which a program gets
  when it opens `/ctl/power` to carry a shutdown through; that takes `CAP_POWER` and a life outside of
  every session, so no program that a person starts can have it. The screen gets each chunk whole before
  the serial line is waited for, so a line that nobody takes from does not cut what the person reads.
- **joey waits with the first login until the renderer has opened its stream**, for five seconds at most.
  A prompt that is written before is not on the screen. It was a race before too, and the log hid it: the
  screen had some text in any case. The renderer's tier (`/dev/beacon`) is the sign, since aurora and
  halcyond both say it right after they have opened the drain.
- **What a person has to know, a program writes to its console.** `login` says there that a session
  could not be started, and that a text session stands in for the graphical one; `joey` that the disk
  does not answer, and that nobody can log in. The reason goes to the log.
- **What a person starts prints to its descriptors.** Its errors and results are for whoever started it, so
  they go where a redirection sends them. joey gives such a tool the console when it runs one at the start.
- **The log does not say who wrote a line.** `SYS_PUTS` refuses a confined process and nobody else, so a
  program that a person starts can write any line there, one that reads like the system's included. Whoever
  acts on a line of the log has to bound what it takes from it: the Mac app shows a person only the five
  things that the power button's driver says of its button (`macrunner/app/src/stuck.rs`).

A SAK on the serial line makes that loud again (section 3.3) and leaves the log where it is. The
kernel's own lines are not the log: they go to both media, or to the UART directly, as before.

## 4. Per-mode summary

| Mode | GPU dev | aurora | `/dev/winsize` | serial EL0 out | the log | ut width from |
|---|---|---|---|---|---|---|
| 1 console | absent | no | `0 0` | ON | serial | CPR → host PTY |
| 1a/2 gpu | present | yes | aurora grid | **SILENT (1b)** | **serial alone** | `/dev/winsize` (aurora grid) |
| 3 SSH | (either) | (either) | n/a (pts) | n/a | as the console's mode says | the `/dev/pts/<n>ctl` winsize |
| default (test) | present | yes | aurora grid | ON | both | `/dev/winsize` (aurora grid; no CPR, no race) |

## 5. Implementation plan + anchors

1. **`run-vm.sh`**: `THYLACINE_DISPLAY=console` → drop the GPU device (reuse the
   `THYLACINE_NO_GPU` device-omission) + append `thylacine.display=console`;
   `THYLACINE_DISPLAY=gpu` (a new value; a real window -- cocoa on the mac
   launcher, with `gpu0` bound to console 0 like the other real backends) →
   append `thylacine.display=gpu`. **Only these two EXPLICIT values emit a
   token.** The pre-existing display backends -- `cocoa` / `vnc:N` /
   `egl-headless` / `dbus-gl` / `dbus` -- stay **testing-hybrid** (serial LIVE, no token),
   and this is not a nicety but a correctness requirement: `ls-gfx-live.exp`
   boots under `vnc:N` and then *logs in over serial, drives serial round-trips,
   and sweeps the serial tee for controlq-desync diagnostics* -- so folding
   `vnc`/`cocoa` into gpu-mode (silencing serial) would break it. (An earlier
   draft of this plan listed `cocoa`/`vnc` as gpu-mode; that was wrong, caught at
   impl by reading `tools/interactive/ls-gfx-live.exp`, and corrected here.)
   (`tools/run-vm.sh:278-329` GPU device block, `:481-503` append block.)
2. **ut width source** (`usr/utopia/libutopia/src/repl.rs` +
   `usr/utopia/shell/src/main.rs`): the §23.5.3 client rule, pts-aware — on a
   pts read the `/dev/pts/<n>ctl` winsize (ut already holds that fd); else read
   `/dev/winsize` and, iff `0 0`, emit the CPR probe. Session-only (the
   bare-spawn boot check does not probe). The render mechanism already consumes
   the reply.
3. **Kernel 1b** (`kernel/cons.c`): a `serial_silent` flag on the cons state; a
   consctl verb to set it; the UART-sink gate in `cons_emit_bulk`/
   `cons_emit_bulk_wait` (leave the drain tap). Audit-trigger surface — cons is
   on the table; run the focused round.
4. **aurora** (`usr/aurora/src/main.rs`): read `/hw/chosen/bootargs` for
   `thylacine.display=gpu`; if present, issue the consctl silence verb after the
   surface is up.

## 6. Verification (as-run)

- **Kernel 1b mechanism** — `test_cons_serial_silent_gate` (kernel/test/test_cons.c):
  deterministic, fails-without-fix. With the drain armed, proves the LOUD path
  reaches both the serial sink (capture) and the tap, the SILENT path drops the
  serial sink but STILL reaches the tap and reports a full write, un-silence
  restores, a renderer-minted (`allow_flags=false`) consctl CAN set the verb, and
  a malformed arg rejects. Runs every boot (1441/1441).
- **ut width parse** — `u-repl-test`'s `winsize / line-wrap` block exercises
  `parse_winsize` (both ctl formats + malformed rejection) + the CPR->set_cols
  path in-guest (joey-gated, every boot).
- **Console-mode boot** (`tools/display-modes/verify-console-mode.exp`,
  `THYLACINE_DISPLAY=console`): asserts no aurora (`joey: /srv/tapestry absent`),
  `/dev/winsize` == `winsize 0 0`, and a clean serial login. This is ALSO the
  positive control for the silence test: login's two prompts and why it refused
  reach serial here.
- **GPU-mode 1b boot** (`tools/display-modes/verify-gpu-headless-1b.exp`,
  `THYLACINE_DISPLAY=gpu-headless` -- the gpu DEPLOYMENT on a `-nographic`
  backend, so it is headless-testable): asserts the boot banner survives on
  serial (direct uart), and that of a login which begins and ends after the
  silence the log's lines are on the serial line, and its prompts and why it
  refused are not. A name and an empty passphrase end that login: on a page an
  Enter alone does not.
- **The renderer's end** -- `tools/interactive/ls-renderer-gone.exp`: aurora is ended while a session is
  on the screen; nobody starts another, the same shell answers on the serial line, and the next login
  there is lines and no page.
- **The log** -- `cons.log_off_the_screen`, `cons.log_of_the_keeper` and
  `cons.sys_puts_is_the_log` (kernel/test/test_cons.c): each posture's two media,
  the line ends, the words that are refused, the end of the renderer, the lines of
  whoever carries a shutdown through, and a program's `t_putstr` from EL0.
- **Default boot** (no flag): unchanged -- test.sh (1441/1441 + G-4) + the
  `aurora: console up` line still reaching serial (aurora did NOT spuriously
  silence, the negative control) all pass as today.

## 7. Owed / v1.x

- The `thylacine` production launcher (the QEMU-bundling `thylacine` command of
  mode 1) is a packaging deliverable, not this chunk.
- The framebuffer SAK / trusted-sink enforcement (TRUSTED-PATH.md §7 "reserved
  then enforced") composes with 1b — both gate the same UART sink — but is its
  own arc.

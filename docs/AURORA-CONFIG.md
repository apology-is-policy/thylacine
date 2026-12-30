# AURORA-CONFIG.md — the Aurora/Tapestry configuration subsystem + the "make Quake real" arc

**Status**: DESIGN. Landed as scripture per the CLAUDE.md "design
conversation → scripture commit FIRST → then code" discipline.

- **2026-07-21** (aux session): the initial pass — Track A (make Quake play)
  + Track B (the config subsystem), with two forks left for signoff.
- **2026-07-23** (this session): **Track B rewritten to the push-on-start,
  per-environment ownership model** (§3), after a design conversation that
  worked through the "Aurora and Halcyon share the compositor but want
  different settings" tension. This SUPERSEDES the earlier §3.5 "launchable
  Kaua configurator" (the config UI is a **built-in overlay**, not a
  spawnable client) and refines the earlier single per-component config file
  into **per-environment ownership**. The §4 forks are resolved.

This doc carries **two tracks** that share the "make the graphics real, not a
demo" spirit:

- **Track A — make Quake truly PLAY** (§2): the interactive-play E2E +
  mouse-look + a frame limiter + multiplayer over `/net`. Largely LANDED
  across the gfx merges (see `project_tapestry_design_pass` memory + the G-7
  close); kept below as the record.
- **Track B — the Aurora config subsystem** (§3): config-as-policy owned by
  the environment and pushed onto the mechanism components at session start,
  with a built-in Turbo-Vision-style OSD (F10) as the front-end.

---

## 1. The unifying insight: config is POLICY the environment pushes (the Plan 9 move)

The compositor's personality is currently frozen at **compile time** — the
Bonfire palette, the 10×22 cell, the `Super+F` chord, the `DEFAULT_DISPLAY_W/H`
(`usr/tapestryd/src/gpu.rs`), the chord `const`s (`usr/tapestryd/src/server.rs`,
`fn is_chord` / the `KEY_F => zoom` match). Track B's thesis: **that personality
is not the component's to own — it is POLICY, owned by the user's ENVIRONMENT
and pushed down onto the components at session start.**

This is pure Plan 9 mechanism/policy separation — the model TAPESTRY.md §14/§15
already espouses for Halcyon ("`halcyon.rc` is a shell script writing files, not
a config DSL; the compositor is a file server"). Track B extends it
**symmetrically to Aurora**, and the payoff is that **Aurora and Halcyon can run
different settings on the SAME shared compositor** (§3.1). The config file
becomes greppable Plan-9 `key value` text; the OSD (§3.6) is the built-in editor
that mutates it and re-pushes live. The precedent that "edit → poke a ctl → apply
live, no restart" works is already in the tree: `/dev/tapestry/ctl` has
`clock-rate` (a live-settable global, `server.rs:2784`).

---

## 2. Track A — make Quake truly PLAY

Concrete, self-contained; ends with the user fragging a host bot over `/net`,
mouse-look and all, at a capped framerate. Build order (cheapest first):

### 2.1 The interactive-keyboard-play E2E (do FIRST — proves the input path)

The timedemo never exercised **input reaching the game through the compositor
focus routing** — the one unproven leg. `tyr-quake` is baked at
`/bin/tyr-quake`, `/quake` data is in the pool, `ut` launches it by bare name.

- Launch `tyr-quake -nosound +map start` from `ut`.
- **Super+F** to zoom the pane fullscreen (the chord vocabulary: Super+arrows
  focus / **Super+F zoom** / Super+Shift+arrows move / Super+H,V split /
  Super+T,S tab,stack / Super+Tab cycle / Super+Shift+Q close).
- Inject WASD/arrow keys via QMP `input-send-event` (routes to the console's
  PCI keyboard → tapestryd → the focused surface).
- Assert Quake reacts (the game frame changes in response, or a `+forward`
  console echo). Send the user a mid-game screendump.

This validates the compositor→client keyboard path for an SDL app. Needs a VM
boot (sequence off any concurrent SMP gate to avoid host contention,
[[feedback-no-host-load]]).

### 2.2 G-7c — mouse-look (#47)

The `TEV_PTR_MOVE/BTN/SCROLL` records are ALREADY reserved in the protocol
("kinds arrive with the tablet device"), and the `SDL_thylacine` pump's
`TEV_PTR_*` arms are already stubbed and waiting
(`usr/ports/sdl2/thylacine/SDL_thylacineevents.c`). Work:

- `virtio-tablet-pci` in `tools/run-vm.sh` (the co-page→PCI rule, like the
  keyboard).
- tapestryd `gather` manifest picks up the tablet function (the I-34
  allowance already carries multiple PCI functions — G-3).
- `usr/tapestryd/src/input.rs` consumes the tablet eventq; the compositor
  scales the absolute axes to display px, hit-tests the pane under the
  pointer, and emits `TEV_PTR_*` with **surface-relative** coords (the
  TAPESTRY.md §18.4 wire semantics — never absolute screen coords, the D5
  wall).
- The SDL pump's `TEV_PTR_*` arms → `SDL_SendMouseMotion`/`SDL_SendMouseButton`
  (relative mode computes deltas driver-side from successive positions).

Audit-light (pure userspace + the manifest); the tablet MMIO/DMA safety is
inherited from the audited virtio-input path.

### 2.3 #51 — the frame limiter (the ELEGANT route)

Interactive Quake presents as fast as it can → spins a vCPU. Don't busy-present:
**block on tapestryd's next FRAME event** (the compositor already ticks at
`clock_hz`, `main.rs:frame_tick`), so the app presents exactly at refresh —
zero core-spin, no tearing, and it composes with the maximize model. Realization:
the `SDL_thylacine` present path (or a `host_maxfps` cvar) gates the present on
receiving a FRAME event from the pump before the next `SDL_UpdateWindowSurface`.
Fall back to a torpor-nanosleep budget (patch 0022) if FRAME pacing is
unavailable. This is also the honest close of the G-7d F1 lineage — the FRAME
clock becomes a *deliberate* pacing source.

### 2.4 Multiplayer over `/net` (the UDP soak test)

`tyr-quake` has `net_udp.c` compiled in (NQ UDP netcode); the pouch
`AF_INET → /net/udp` path is live; DHCP hands the guest the slirp gateway
(10.0.2.2). The **guest side already works**. New work is HOST-side: a Quake
server on the Mac (`quakespasm -dedicated` or a `-DSERVERONLY` tyrquake build),
a slirp UDP route in `tools/run-vm.sh`, and the guest `tyr-quake +connect`.
Then real game traffic pounds netd's dataplane — `go build`-is-the-oracle
applied to the network. **Note**: netd `/net` is main-track's; the CLIENT side
+ the host recipe are pure aux; any netd change coordinates with main.
Candidate NET-arc stress fixture (#52).

---

## 3. Track B — the Aurora config subsystem (push-on-start, per-environment)

### 3.1 The ownership model — environment = policy, components = mechanism

The tension the design conversation worked through: **Aurora and Halcyon want
different settings, but they share the compositor.** The presentation stack is
three roles:

- **tapestryd** — the compositor: owns the GPU/scanout, the keyboard, the chord
  plane, resolution, panes. **SHARED** by both environments (TAPESTRY.md §14:
  Halcyon is "the compositor's first client").
- **the renderer** — Aurora's cell grid → pixels; Halcyon's TTF surfaces.
  **Per-environment.**
- **the environment** — the session leader `login` hands the session to (A-5).

The factoring that resolves the tension:

- **Components are mechanism.** tapestryd and the renderer HOLD whatever they
  are told; they own no persisted personality.
- **The environment is policy.** Each environment (Aurora, Halcyon) owns its
  OWN complete config and, as the session leader, **PUSHES** it down on session
  start — `mode W H` / `chord ...` / `gaps ...` to the compositor ctl, palette /
  font to its own renderer. Switch environments → the new session leader
  re-pushes ITS config, overriding.

Different settings per environment falls straight out, and the compositor is
stateless-of-personality between sessions. This is exactly the Plan 9
mechanism/policy discipline already applied to Halcyon (`halcyon.rc` is policy;
the compositor is a file server), made symmetric across both environments.

### 3.2 The config files — per-environment, with a pre-login system default

- **Per-user, per-environment**: `$home/lib/aurora` and `$home/lib/halcyon` —
  each a COMPLETE `key value` config (one setting per line, `#` comments) its
  environment pushes. This **refines** the 2026-07-21 single `$home/lib/tapestry`:
  config is owned by the ENVIRONMENT, not keyed to the shared component.
- **System defaults for pre-login**: tapestryd + aurora come up for the LOGIN
  SCREEN before any user session exists, so there is no environment to push. A
  system default (`/lib/aurora/config`, `/lib/tapestry/config`) seeds the
  pre-login state; the per-user file pushes AFTER login. The Plan 9 `/lib`
  default + `$home/lib` personal idiom (per-user files are Stratum-home-backed
  → persistent + per-user-encrypted for free).
- **The writer defines the tier (the cfg-2 refinement, 2026-07-23 — forced by
  an isolation fact the original pass did not confront):** aurora is a
  PRE-LOGIN SYSTEM process (spawned by joey post-pivot, `PRINCIPAL_SYSTEM`,
  the full system namespace); the user's home is per-user-encrypted and
  mounted in the SESSION's namespace — so aurora can never read or write
  `$home/lib/aurora`, and must not. Ownership therefore splits by writer:
  - `/lib/aurora/config` is **the device's memory** (the monitor-OSD
    semantic — a monitor persists its own OSD settings): aurora READS it at
    startup (the pre-login theme) and the F10 OSD WRITES THROUGH to it
    (write-tmp + fsync + rename, the A-1.6 swap discipline). Baked with
    defaults by the host populate (the `/lib/ndb/local` pattern).
  - `$home/lib/aurora` is **the session's**: read AND written session-side
    only, pushed to the components at session start. The renderer push
    channel is **in-band private OSC over the console wire** (the
    terminal-native mechanism — xterm's dynamic-colors OSC 10/11 shape; the
    drain already carries every console byte to aurora, so the channel adds
    ZERO new kernel/9P surface); a tiny session tool emits it at login.
    A session push applies for the session; it does NOT rewrite the system
    file. An OSD "save to my profile" needs a session-side agent — a
    recorded seam, not v1.0. **The session-scoped lifetime is realized by
    reset-first (cfg-2b as-built)**: aurora is a boot-long process, so
    `aurora-push` ALWAYS emits a `reset system` verb (re-seed from the
    system file) before the user's lines — every session start is
    deterministically *system defaults ⊕ user overrides*, and a stale
    prior-session push dies at the next login. The channel's trust posture
    is the xterm dynamic-colors one (any console writer can emit it):
    cosmetic, session-scoped, non-persisting, aurora-local ONLY — it must
    NEVER gain a persisting or authority-bearing key (the write-through
    stays OSD-only; the compositor tier rides the gated ctl, §3.3, never
    OSC).
- **Format**: plain `key value` text — greppable, hand-editable, ndb-adjacent
  (netd already parses ndb); no binary format, no ABI. Example (Aurora):
  ```
  mode        1280 1024     # or: mode auto (the host's size or a whole fraction of it; follows the host's window)
  font-size   8             # Cornucopia cell advance: 10 (default) .. 6 (cfg-5)
  theme       bonfire       # aurora palette
  gaps        4             # inter-pane gap px
  zoom-policy  letterbox    # fixed-size-app placement (§3.5)
  chord       super+f zoom
  chord       super+t tab
  ```

### 3.3 The apply-authority gate (the leak-closer — LOAD-BEARING new work)

**The whole design's soundness rests here.** GROUND TRUTH
(`usr/tapestryd/src/server.rs::global_ctl`, verified 2026-07-23): the global ctl
is currently **UN-gated for authorization** — `clock-rate <hz>` is a real global
mutation any connected client that can reach `/dev/tapestry/ctl` may write.
Access is purely namespace-shaped (I-1/I-28: the mount must be in your
territory). *Surface* ctls ARE ownership-gated (`surf_owned`, server.rs:2765);
the GLOBAL ctl is not.

The push-on-start model adds the first AUTHORITY-BEARING global verbs — `mode` /
`chord` / `gaps` reconfigure the SHARED hardware. These MUST be gated to the
SESSION LEADER (the environment), or the privilege leak reopens: a
hosted-in-Halcyon aurora terminal, or any app in a territory that includes
`/dev/tapestry`, could drive the system resolution. **This gate is what lets the
OSD be renderer-owned (§3.6) without being a privilege hole** — the trust lives
in *who may apply* config to the shared compositor, not in *who draws or owns* it.

The gate mechanism — **RESOLVED at cfg-3 (2026-07-23; ground-truth-driven)**:

- **Peer-identity, realized as the kernel renderer-role stamp.** Every
  libtapestry client opens `/srv/tapestry` itself (`Surface::fullscreen`/`open`
  → open=connect → a FRESH SrvConn per client), so tapestryd holds a
  kernel-stamped per-conn identity (`t_srv_peer` on the accepted handle). The
  discriminator the identity record lacked — "is this peer THE bound console
  renderer?" — is added as **`SRV_PEER_FLAG_CONSOLE_RENDERER`**, bit 0 of
  `srv_peer_info.flags@32` (previously reserved-0 → APPEND-ONLY ABI), stamped
  inside the same alive-gated `g_proc_table_lock` walk as `caps` against the
  G-4 single-holder `g_console_renderer`; a dead/reaped peer fail-closes to 0
  exactly like caps. tapestryd checks it **per authority write** (live →
  revocation-correct when the role moves or its holder dies). This is the
  "kernel-side session-leader signal" §6 anticipated, landed with full kernel
  treatment (kernel test + ARCH §25.4 addendum + the SMP gate re-run).
- **The admitted set at v1.0 = {the bound console renderer}.** Aurora IS both
  the renderer and the environment (AURORA.md §2), so the environment-that-
  exists is exactly the role the kernel already tracks single-holder. The
  *session-leader* admission (a session-side environment pushing compositor
  config) is the Halcyon-era extension, landing with the task-#42
  multi-untrusted-client model — the gate grows an admitted set, it does not
  change shape. **REALIZED at H-4 (D, ratified 2026-09-02): the session-leader is a login-spawned, user-authority session tool; the compositor admits it as a `Session(principal)` actor keyed on the kernel-stamped principal (HALCYON.md 13.6), no new kernel grant.**
- **Namespace-only confirmed insufficient — and the shared mount is denied by
  construction**: the `/dev/tapestry` mount is joey's own `/srv/tapestry` conn
  MREPL-mounted, so any session write through it arrives with JOEY as the
  conn peer — never the renderer → E_PERM. Authority requires your OWN conn
  AND the live role; the mount conveys visibility only.
- **`clock-rate`: FOLDED under the gate.** Ground truth: no writer exists
  anywhere in the tree (only the server arm + the ctl read format + comments),
  so gating costs nothing — and grandfathering an ungated global mutation
  would contradict the chunk's point. Supersedes the G-6d F3
  "same-session-trust" doc'd posture.
- **The determinism verbs (`test-mode`/`tick`/`probe-screen`) are gated on
  their own axis, in every image** (operator vote 136, 2026-11-17, #880;
  supersedes "stay OUTSIDE the gate"). `test-mode on` freezes EVERY surface's
  FRAME clock, and `probe-screen` reads a texel of the COMPOSED screen (a GPU
  readback on a 3D screen) and says it on tapestryd's console, up to 64 per
  tick -- a display stall, a console flood that costs a readback per line,
  and screen content written into the console log. So a conn is admitted
  only if its LIVE peer holds the console-RENDERER role, or its live peer's
  session OWNS the console (`SRV_PEER_FLAG_CONSOLE_OWNER`, the "person at the
  keyboard" axis NOCTURNE.md 6.8 already reads) AND its principal is a user
  principal (never SYSTEM, NONE or INVALID). Who that admits depends on the
  image. On the shell (`ut`) image login gives the user's shell console
  ownership, so the in-guest battery run from it is admitted. On the Halcyon
  session image no session owns the console during a graphical session (joey
  relinquishes it at bringup and login grants it only to `ut`, never to
  `halcyond --session`), so there the verbs are renderer-only; that fails
  closed, and no gate drives them from a pane. A system service, another
  session, a `none`-dropped process and a SYSTEM mounter's shared mount are
  refused with E_PERM, per write (revocation-correct, like the renderer
  axis); tapestryd says a refusal on the console only when the boot's
  refusal count reaches a power of two, with the total (the connect-refused
  rule), so no client can flood the console or silence it. A frozen clock
  ends when the conn that last turned it on closes (every hold released), so
  a battery that dies mid-test cannot leave the display frozen for whoever is
  admitted next. The earlier exemption
  leaned on a production strip no build performed; the strip is now real and
  is the second layer: the `TEST_LEVERS=n` build config (the production
  preset) builds tapestryd, halcyond and lictor without the `test-mode` cargo
  feature, a determinism verb from an ADMITTED caller answers E_OPNOTSUPP (a
  refused caller gets E_PERM first, in every build), and build.sh and
  `tools/check-production.sh` prove the strip from the built binaries'
  content (BUILD-CONFIG-DESIGN.md 4.2). The build shape is not hidden: the
  global-ctl read reports `test-mode on|off` only when the feature is
  compiled in, and an ungated `release` answers E_OPNOTSUPP in a stripped
  build. `release` (the word alone or `release <surface>`, never a prefix)
  stays outside the gate: its F2 ownership gate already limits it to the
  caller's own surfaces. Global-ctl READS stay ungated (the geometry query
  every client boots on).

Because this touches the compositor's trust boundary, the gate lands with a
**focused audit pass** (unlike the rest of the OSD, which is pure aux).

### 3.4 The three resolution layers (do NOT conflate them)

Reframed as values the environment PUSHES (they were always three distinct
things):

1. **Display / scanout resolution** — what the whole screen runs at. Machinery
   EXISTS: `gpu.set_scanout(resource_id, w, h)` + `self.width/height`
   (`gpu.rs`). New work: a gated `/dev/tapestry/ctl` verb `mode W H` (or
   `mode auto`) that re-sets the scanout AND fans a CONFIGURE out to every
   surface + aurora (the G-6b reweave protocol already drives per-surface
   resize). Validation (refined at cfg-3): base virtio-gpu reports ONE
   preferred rect (GET_DISPLAY_INFO), not a mode list — so `W H` validates
   against sane bounds (320×200..3840×2160; the screen buffer stays under
   the 64-MiB weave cap) and `mode auto` re-probes GET_DISPLAY_INFO
   (non-mutating query) and takes the mode FITTED to the reported rect
   (amended 2026-11-11; the rule is the paragraph after this one). The
   scanout swap
   mints a FRESH per-generation screen resource (bind-then-flush per #57;
   the old screen freed only after the rebind); held presents drop (stale
   geometry); the layout recompute + the fan ride the audited
   `reconcile()` unchanged.

   **The fitted mode, and a display that follows its host (amended
   2026-11-11).** The reported rect is whatever the host's window happens
   to be, and not every rect can be a mode: one outside the bounds, one
   whose fullscreen surface (three buffers) is over the weave cap, or one
   whose screen and fullscreen surface cannot be allocated together just
   now, cannot. So the mode for a reported rect is found
   by ONE rule (`libhalcyon::display::fit_mode`): the rect itself if it can
   be a mode; else the rect over 2, times 2, over 3, times 3, over 4, times
   4, the first that can; if none can, the mode that stands stays (at boot,
   when none stands yet, 1024×768). A whole factor keeps the host's picture
   of the screen sharp, and a scale derived from the EDID needs no rule of
   its own: the EDID's millimetres under half the pixels are half the DPI.
   A scale the platform DECLARED is carried to the mode by the mode's size
   over the rect's, whoever chose the mode (`docs/HALCYON-SCALE.md` section
   3, amended twice on 2026-11-12 under the operator's standing
   authorization of 2026-09-01; until then it stood unchanged, and a
   5120×2880 display declared at 200 came up at 2560×1440 with everything
   at twice its size). The rule is used in three
   places, and only there:
   - **at boot**, for the compositor's first mode (before this amendment
     the boot adopted any rect unchecked, and a display of 3456×2160 came
     up with a screen and no session on it: measured 2026-11-11);
   - **by `mode auto`** (which used to adopt the rect or refuse it);
   - **after a display event** (`VIRTIO_GPU_EVENT_DISPLAY`: the host's
     window was resized or moved to another display). The compositor
     follows it once the host's display has stood for 150 ms, so a train
     of events is one mode change.

   An explicit `mode W H` is NOT fitted: it is judged by the same test of
   a size, refused if it cannot be a mode, and it PINS the mode. (A declared
   scale is carried to it as to a fitted mode.) A pinned
   mode stands whatever the host's window does, until a `mode auto` that
   is accepted, which also resumes the following (one that is refused
   leaves the mode that stood, and the pin). A display event under a pin
   changes no mode: the host is asked for its rect and its EDID, and the
   scale is derived again for the mode on the display that is now
   (amended 2026-11-12 under the same authorization; until then the scale
   stood); what that asking leaves owed is asked again as a follow's is.
   The same is done where a display event leads to no mode: the mode that
   stood is on another display. A mode change that cannot be
   made leaves the mode that stood. One that was made, and whose screen the
   device has not taken, stands as made, and so does one whose display's
   EDID is still unread: the screen is bound again while the device
   answers, and until the EDID is read the scale that stood stands, since
   the millimetres held are the display's that was. An event's asking is
   made again a bounded number of times. Whatever is shown, a scanout
   command that the device did not answer leaves the compositor not knowing
   what the device scans, and it settles that once the device answers
   again: it binds its screen again, at once or 300 ms after a bind of its
   own that failed, or it asks the one client shown to draw, whose next
   present settles it, and asks again at growing intervals, 9.6 s at most,
   while that client does not. (A
   persisted fixed mode is pushed as `mode W H` at
   startup, so it is pinned; a persisted `auto` pushes nothing, and the
   boot's fitted mode follows the host.) No mode changes while the trusted
   screen is up: an event that arrives then is followed after it comes
   down. Precedent: a Linux guest's virtio-gpu driver turns the same event
   into a hotplug and its compositor takes the new preferred mode; a
   guest that cannot run the host's full pixel count runs a whole fraction
   of it (what Parallels calls Scaled). Decided on the aux track under the
   operator-away grant, not by a vote: the operator may overturn it.
2. **Aurora cell/font size** — the shell's *effective* text resolution.
   **AS-BUILT (cfg-5):** `font-size <advance>` picks one of SEVERAL baked
   Cornucopia atlases (the SAME outline at progressively smaller cell advances
   — 10 (the default face, 10×22) down to 6 (6×14); `cornucopia::ADVANCES`).
   The reserved `font-scale <float multiplier>` was replaced by this discrete
   enum: the runtime has no TTF rasterizer, so a continuous scale would need
   one — the user's call (2026-07-23) was several pre-baked sizes, which fits
   the pipeline (a re-bake at `--advance N`) and stays crisp at every step. A
   smaller cell → more cols/rows at the same display px. The setting is the size
   on a display of 100%; at a larger display scale the console draws with the
   baked size next under the product, as long as 80 x 24 stay (HALCYON-SCALE 6;
   operator, 2026-12-29). The winsize cascade
   (§3.4 / #55) reports the new grid. Renderer-side (a different atlas + the
   Metrics rebuilt), NOT a GPU mode change and NOT gated (no compositor
   round-trip). Continuous scaling / anti-aliased vector type is the
   Halcyon-era runtime-rasterizer surface, not Aurora's crisp-bitmap console.
   What most users mean by "bigger text."
3. **What a program requests** (Quake) — you cannot *force* an app's requested
   size. What the compositor controls is the **zoom / placement policy** on
   `Super+F`: **letterbox** (RESOLVED 2026-07-21 — `Comp::letterbox()`, the one
   geometry authority; nearest-neighbor scale, bars are pane background;
   #56 latches by present style so an accumulator client crops instead). The
   config exposes `zoom-policy` with letterbox as the default.

### 3.5 Runtime chords (the one tapestryd behavior the environment pushes)

Today the chord dispatch is a compile-time `match` on key codes. For remapping
it consults a **runtime map** built from the config's `chord` lines — pushed by
the environment at start + on the OSD's re-push. The chord PLANE reservation
(Super-held swallows everything — G-6c) is unchanged; only the code→action
binding becomes data. On the audited G-6c surface — prosecute that the
swallow-set / press-release pairing stays intact across a live rebind (a rebind
mid-chord). The rebind arrives via the gated global ctl (§3.3), so only the
session leader can remap.

### 3.6 The OSD — the built-in overlay (SUPERSEDES the old §3.5 Kaua app)

The config UI is a **native built-in overlay in the renderer**, NOT a spawnable
client. For Aurora: **aurora draws it** — it already has the Cornucopia atlas +
cell grid + `render_rows`, and it already RECEIVES F10 as a `TEV_KEY` and drops
it (`main.rs::key_bytes` has no arm for code 68), so intercepting it is nearly
free. (Since 2026-12-28 the function keys reach the console's program, through
the table that a tile uses, and Alt with a letter is ESC and the letter; F10
alone stays aurora's.)

- **Trigger**: plain **F10** — aurora-local grab (aurora eats it from its own
  event stream when the console pane is focused; no global key-shadow, no
  compositor change for the trigger). `Super+F10` is the alternative if a
  global, always-available grab is ever wanted (that would move the grab to the
  compositor chord plane).
- **Style**: deliberately **Turbo-Vision raw** — double-line box borders
  (Cornucopia box-drawing block), a DISTINCT high-contrast palette (the classic
  TV blue field / gray dialog / yellow highlight / red accent) so it reads as
  "system dialog, not your Bonfire session," a drop shadow, a block cursor.
  Contrasty vs Kaua's fine style, by design — this is what signifies "an Aurora
  built-in," and "leave the pretty configuration to Halcyon."
- **Behavior**: live-applies immediately (the renderer's own state; the
  compositor tier later via the gated ctl §3.3) AND persists by WRITING
  THROUGH to `/lib/aurora/config` — the system tier the OSD, as part of the
  pre-login system renderer, legitimately owns (§3.2 "the writer defines the
  tier"; the per-user `$home/lib/aurora` is the session's, pushed via OSC).
  The reweave/resize fan-out rides the audited G-6b CONFIGURE protocol.
- **Scope (v1)**: Display (mode/resolution — LIVE since cfg-3: the Mode row
  cycles a pending preset, Enter applies through the gated ctl, persists on
  acceptance; zoom-policy info) + Appearance (palette, cursor; **Font — LIVE
  since cfg-5**: the Font row cycles the baked cell sizes, applies live like
  theme [renderer-local, no gate], the value shows the resulting cell dims,
  persists on change); Chords + Session as later tabs. The system/display
  tier.
- **Trust**: "Halcyon can never invoke it" holds by construction — it is not a
  program, it is part of the Aurora renderer; Halcyon is a different environment
  with its OWN settings UI over its OWN config file. The apply-authority gate
  (§3.3) is what stops a hosted aurora terminal from driving the shared
  compositor even though the *Aurora environment* legitimately can.

Kernel byte-unchanged for the OSD itself (pure aux). The one component that
touches a trust boundary is the §3.3 apply-authority gate.

---

## 4. Resolved design decisions

1. **Ownership model** — RESOLVED (2026-07-23): **environment owns config,
   pushes to mechanism components on session start** (§3.1). Alternatives
   considered + rejected: (a) *compositor owns all config* — cannot give Aurora
   and Halcyon different settings on the shared compositor; (b) *renderer /
   client owns config and pushes it ungated* — reopens the privilege leak (any
   client drives the shared hardware). The push model + the §3.3 apply-authority
   gate gets both properties (per-environment settings AND no leak).
2. **Config file** — RESOLVED: per-environment `$home/lib/{aurora,halcyon}` +
   system `/lib/...` defaults for pre-login (§3.2). Refines the 2026-07-21
   per-component `$home/lib/tapestry`.
3. **The OSD** — RESOLVED: built-in aurora-drawn Turbo-Vision-raw overlay,
   F10, edits + live-pushes (§3.6). SUPERSEDES the 2026-07-21 launchable-Kaua-app
   design.
4. **Apply-authority gate** — RESOLVED as REQUIRED (§3.3); the mechanism
   PINNED at cfg-3 (2026-07-23): peer-identity via the kernel
   `SRV_PEER_FLAG_CONSOLE_RENDERER` stamp (append-only `srv_peer_info.flags`
   bit), checked live per authority write; admitted set at v1.0 = {the bound
   console renderer}; `clock-rate` folded under the gate; the determinism
   verbs stay feature-stripped outside it. The leak-closer.
5. **Config scope** (both `/lib` defaults + `$home/lib` personal) and **zoom
   policy** (letterbox) — carried from the 2026-07-21 resolved forks, unchanged.

---

## 5. Sequencing

- **Track A** (largely landed across the gfx merges) — the record is §2.
- **Track B** (this arc). Build-order refinement (2026-07-23, at chunk 1):
  the trust boundary touches ONLY the compositor tier (`mode`/chords/gaps →
  the gated ctl); the **aurora-local settings (theme, cursor) apply with no
  gate at all** — so the visible artifact front-loads and the single
  audit-bearing chunk lands last, cleanly scoped, with a working UI to
  drive it:
  1. **The OSD shell + Appearance** (§3.6; pure aux, gate-free) — F10, the
     Turbo-Vision panel, Display info-only + Appearance live-applying the
     aurora-local settings (session-lived). CHUNK 1 — BUILT.
  2. **Config-file persistence + push-on-start** (§3.2), split by tier:
     **cfg-2a** — the SYSTEM tier: bake `/lib/aurora/config`, aurora reads it
     at startup (pre-login apply), the OSD writes through (the persist loop
     closes; the monitor-OSD semantic). **cfg-2b** — the PER-USER tier: the
     private-OSC push channel + the session push tool + the login hook.
  3. **The compositor tier + the apply-authority gate** (§3.3/§3.4) — the
     `mode W H` verb + the CONFIGURE fan-out (composes G-6b's
     generation-fence reweave), landing WITH the gate + its focused audit
     pass (do not ship an ungated `mode`); the OSD's Display section goes
     live here. CHUNK cfg-3 — BUILT + AUDITED (the kernel renderer-role
     stamp + the DEFAULT-DENY gate on `mode`/`clock-rate` + the OSD
     Display live + push-on-start + the OSC allowlist with the F1
     control-byte reject; `ls-gfx-mode.exp` [9 legs] + the battery gate
     leg + `devsrv.srv_peer_renderer_flag`; focused-audit close 0 P0 /
     1 P1 / 0 P2 / 3 P3, NOT dirty — see `memory/audit_cfg3_closed_list.md`).
  4. **Runtime chords** (§3.5) + the niceties (gaps etc.) — additive, each
     a small component read of a pushed value. CHUNK cfg-4 — BUILT +
     AUDITED (the runtime chord table in `chords.rs` [defaults byte-
     identical to the old match; the swallow-set independent of the table
     so a live rebind never leaks a half key-pair] + the gated
     `chord`/`chord-reset`/`gaps` verbs [default-deny by the cfg-3 gate,
     no gate-line change] + the config parse/round-trip + aurora's
     startup push; `ls-gfx-chords.exp` [env-gated THYLACINE_AURORA_CFG4=1,
     6 legs: gaps + unbind + rebind + toggle] + the battery gate leg;
     focused-audit close 0 P0 / 0 P1 / 1 P2 / 6 P3, NOT dirty — see
     `memory/audit_cfg4_closed_list.md`). **THE AURORA-CONFIG ARC (Track
     B) IS COMPLETE.**

## 6. Seams + coordinate-with-main

- The `mode W H` reconfigure-all rides the G-6b CONFIGURE/reweave protocol
  (already audited) — no new invariant, but re-run the `tapestry_present.tla`
  buggy cfgs if the retire/reweave ordering is touched.
- The apply-authority gate is the ONE trust boundary — a focused audit pass, and
  if the chosen mechanism needs a kernel-side session-leader signal (vs a
  tapestryd-side peer-identity check) that is a coordinate-with-main item.
- The runtime chord table is on the G-6c surface — the swallow-set discipline
  (256-bit plane, press/release pairing) must survive a live rebind.
- Halcyon's own config + settings UI (its `$home/lib/halcyon` + pretty settings)
  is Phase-8 work; Track B builds only the Aurora half + the shared-compositor
  gate the Halcyon half will reuse.

## Cross-references

- `docs/TAPESTRY.md` §14 (Halcyon / the anti-window environment), §15
  (layout-as-9P / the compositor is a file server), §18.3 (the reweave
  protocol), §18.5 (`/dev/tapestry` tree).
- `docs/AURORA.md` §2 (Aurora names the renderer AND the environment), §4 (the
  `/dev/cons` backend + the winsize contract), §7 (the Halcyon relationship).
- `docs/KAUA.md` (the app-side TUI substrate — the "fine" style the OSD
  deliberately contrasts).
- `usr/tapestryd/src/server.rs::global_ctl` (the ctl the gate lands on),
  `usr/aurora/src/main.rs` (the renderer the OSD lives in).
- Tasks: #47 (mouse), #51 (frame limiter), #52 (multiplayer /net).

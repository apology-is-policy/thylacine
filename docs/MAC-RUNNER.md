# MAC-RUNNER -- Thylacine as a Mac app: the outer-shell runner

**Status: DESIGNED 2026-11-10, BEING BUILT. Binding.** The operator set the goal and the
constraints (section 2) and voted eight of the forks (section 11); the other seven stand
as recommended and are the operator's to overturn. Built so far: the window (4.2), the line
to the Mac (4.4), and the app that starts its own machine in the hidden helper (4.1, 4.6,
4.7); a section says "as built" where the code settled something the design left open or
had otherwise. Of section 9's measurements only the ones a finding calls "measured on the
M2" have run, and a measurement that contradicts a finding amends this document before
code follows it.

**Who read what.** A research agent (Fable 5.1) wrote the findings from source reads on
2026-11-10; every claim it could not verify is marked UNVERIFIED with what settles it.
The main session re-read these in the cited source and they hold: QEMU v11.1.3 creating
Apple's in-kernel GIC (`target/arm/hvf/hvf.c:1357-1360`) with vmstate
(`hw/intc/arm_gicv3_hvf.c:785`); QEMU's `LICENSE:8`; the `Listener.Unix.Map` interface
(`ui/dbus-display1.xml:473-492`); virglrenderer's `src/venus/vkr_metal_helpers.m` and its
use of `VK_EXT_external_memory_metal`; qemu-display's MIT licence; and every `tree:`
citation in B5, E1 and H1 (two of which it corrected). Every other source citation is the
research agent's reading, not re-read.

Evidence conventions. `qemu-10.1:` = gitlab.com/qemu-project/qemu `stable-10.1` at
`29e39cbd` (v10.1.5, 2026-03-17). `qemu-11.1:` = tag `v11.1.3` at `005c61c0` (2026-10-28,
the newest release when read). `utm:` = github.com/utmapp/UTM main, cloned 2026-11-10.
`virgl:` = gitlab.freedesktop.org/virgl/virglrenderer main at `6fb4cbb7` (2026-11-09).
`qd:` = gitlab.com/marcandre.lureau/qemu-display main. `tree:` = this repository.
`SDK:` = the installed MacOSX.sdk (15.5). "measured on the M2, 2026-11-10" = a probe on
an Apple M2 MacBook Air, macOS 26.4: a C program, ad-hoc signed with
`com.apple.security.hypervisor`, calling Hypervisor.framework directly. The clones are
not in-tree; re-clone at the named commits to re-read.

---

## 1. Goal

Download a DMG, drag Thylacine to Applications, allow it once in System Settings, click
the Dock icon: Thylacine boots inside a native window that can go fullscreen, with the
Mac's clipboard, folders, display scale, audio and power state flowing across. Easy to
get, launch and work with -- the way Parallels makes Windows useful. A custom runner over
a maintained QEMU fork, never bare QEMU, with a guest-side driver for host interop.
Target every Apple-silicon Mac on macOS 15 or later (vote M3), and run best on the
operator's M2 Air (macOS 26.4).

Non-goals (v1): running other guests; USB passthrough; bridged networking; App Store or
notarized distribution; Intel Macs (vote M3).

## 2. Decisions (the operator's, 2026-11-09 and 2026-11-10)

**The goal, in the operator's words.** "I want Thylacine to be useful running on MacOS
under HVF -- Imagine Parallels running Windows on a Mac. In order to be useful, it needs
to be easy to get, easy to launch, and easy to work with -- you should just be able to
click a Thylacine icon in your dock to start it in an "outer shell" window with a
possibility of fullscreen." And: "Don't be bound by the limitations of my Mac M2 Air, we
want to target every Mac, even the newest ones. But it should of course run the best way
possible on mine."

**Constraints stated before the research.**
1. The app OWNS its window; QEMU runs headless underneath and is never visible (no QEMU
   window, Dock icon, menu or name): "I don't want the users to see QEMU."
2. Rust for the app (Swift not required).
3. An unsigned DMG; users allow it via System Settings > Privacy & Security > Open Anyway.
   No Developer ID, no notarization. Ad-hoc signing IS needed: see finding P1.
4. QEMU is patched (a maintained fork and patch queue) to widen hardware 3D on macOS.
5. gpu0 renders into a rect in our own window.

**Votes (2026-11-10; each names the fork of section 11 it settles).**
- **M1** (F1, F3): QEMU is a hidden helper. Our fork runs as an XPC service inside the
  `.app`, shipped as a separate GPLv2 program with a source offer; the app is GPLv3;
  nothing is linked across.
- **M2** (F4): 3D is virgl first (virgl -> ANGLE -> Metal), then Venus (MoltenVK;
  KosmicKrisp on macOS 26+), both in one build.
- **M3** (F9): Apple silicon, macOS 15 or later. No Intel build.
- **M4** (F13): closing the window suspends the VM to disk; Quit shuts it down.
- **M5** (F6): interop is 9P over a virtio-serial port, served by the app and mounted at
  `/mnt/mac`, with the shared folders inside that tree. No `-virtfs` shortcut.
- **M6** (F12): keys are taken while focused, and fullscreen blocks process switching,
  with no permission asked; an optional "full grab" setting asks for Input Monitoring.
- **M7** (F10): updates by Sparkle 2 with EdDSA, pending measurement M-7.
- **M8** (F2): the fork starts from QEMU 11.1.x stable.

The vault records these as `dec-2026-11-10-mac-runner`.

---

## 3. Findings that bound the design

Numbered so the architecture and the forks can cite them. Each is a verified fact unless
marked UNVERIFIED.

### 3.1 Process model and licensing (question A)

**A1. QEMU has an in-process hook, and UTM uses it.** `qemu-10.1:system/main.c:58-66`
declares `int (*qemu_main)(void)`; on Darwin it defaults to `os_darwin_cfrunloop_main`
(`CFRunLoopRun()` on the main thread) and `main()` runs `qemu_default_main` (the BQL main
loop) on a detached thread (`main.c:85-93`). `ui/cocoa.m:2164` sets `qemu_main = cocoa_main`.
The per-target emulator is built as `static_library('qemu-' + target, ...)`
(`qemu-10.1:meson.build:4413`); UTM packages it as a dylib and `dlopen`s it, resolving
`main` / `qemu_init` / `qemu_main_loop` / `qemu_cleanup` by `dlsym`
(`utm:QEMULauncher/Bootstrap.c:15-45`), then calls `qemu_init(argc, argv, envp)`.

**A2. UTM's macOS process model is three processes, not one.** `QEMUHelper` is an XPC
service (`utm:QEMUHelper/QEMUHelperProtocol.h:31` `startQemu:...`; `QEMUHelper.m:119-147`
launches an `NSTask`) that spawns `QEMULauncher`, a separate executable which dlopens QEMU
(`Bootstrap.c:113-120`, or `startQemuFork` at `:92-110` for the fork variant), and
`QEMURenderServer` (virglrenderer's Venus render server, `render-server-mode=process`,
`utm:scripts/build_dependencies.sh:796-800`). Entitlements: `QEMUHelper.entitlements` =
app-sandbox, application-groups, audio-input, allow-jit, files.bookmarks, **hypervisor**,
network.client/server, **com.apple.vm.networking** (signed variant only -- the `-unsigned`
variant drops vm.networking and adds `cs.disable-library-validation`);
`QEMULauncher.entitlements` = app-sandbox, allow-jit, `com.apple.security.inherit`,
hypervisor, vm.networking; `QEMURenderServer.entitlements` = app-sandbox + inherit.
On iOS (no fork/exec of foreign binaries) UTM links QEMU in-process; on macOS it does not.

**A3. QEMU's licence.** `qemu-10.1:LICENSE:8-9`: "The QEMU emulator as a whole is released
under the GNU General Public License, version 2." Lines 11-19: parts carry their own
GPLv2-compatible licences; files with no header are "GPLv2 or (at your option) any later
version"; since July 2013 GPLv2-ONLY contributions are accepted only for `bsd-user/`,
`linux-user/`, `hw/vfio/`, `hw/xen/xen_pt*` -- none of which is in a macOS aarch64
system-emulator build (vfio and xen are Linux-only) -- but older v2-only files may exist
elsewhere, so the *whole* must be treated as GPLv2-only. Consequence (my reading of the GPL
texts and the FSF FAQ, not legal advice): (a) **linking** QEMU (static `.a` or dylib, incl.
`dlopen` of a QEMU-derived dylib that the app calls into) into a GPLv3 app makes one
program whose combined terms must satisfy both licences, and GPLv2-only and GPLv3 are
incompatible -- not distributable; (b) a **separate helper process** talking over sockets /
XPC / shared memory is the "arm's length" case: QEMU stays GPLv2 (we ship its source and our
patches under QEMU's terms), the app stays GPLv3, the guest driver is in-tree GPLv3. The
licence alone forces the helper-process model. UTM's own licence is Apache-2.0
(`utm:LICENSE`), and UTM ships QEMU as separate binaries -- consistent with (b).

**A4. The hypervisor entitlement is required in the process that calls Hypervisor.**
Apple: `com.apple.security.hypervisor` -- "The entitlement is required to use the
Hypervisor APIs in any process" (developer.apple.com, bundleresources/entitlements, macOS
11+). Measured on the M2, 2026-11-10: an ad-hoc-signed C probe carrying that entitlement
got `hv_vm_create` rc=0. So the HELPER binary is the one that must be ad-hoc signed with
the entitlement; the app can carry it too but need not.

### 3.2 Display path (question B)

**B1. The D-Bus display interfaces** (`qemu-11.1:ui/dbus-display1.xml`; 10.1 is identical
but for `Chardev.VCEncoding`): `org.qemu.Display1.VM` (Name, UUID, ConsoleIDs,
Interfaces), `.Console` (`RegisterListener(h fd)`, `SetUIInfo(width_mm q, height_mm q,
xoff i, yoff i, width u, height u)` at xml:94-101, Label/Head/Type/Width/Height/
DeviceAddress), `.Keyboard` (Press/Release by qnum keycode, Modifiers), `.Mouse` (Press,
Release, `SetAbsPosition`, `RelMotion`, IsAbsolute), `.MultiTouch`, `.Listener` (`Scanout`
= pixels in-band, `Update` = damage rect pixels in-band, `ScanoutDMABUF`/`UpdateDMABUF`,
`Disable`, `MouseSet`, `CursorDefine`), `.Listener.Unix.Map` (`ScanoutMap(h fd, offset,
w, h, stride, format)`, `UpdateMap(x, y, w, h)`), `.Listener.Unix.ScanoutDMABUF2`
(multi-plane), `.Listener.Win32.Map` and `.Listener.Win32.D3d11` (`ScanoutTexture2d` with a
shared D3D11 texture handle, `UpdateTexture2d`), `.Clipboard` (Register, Unregister,
Grab(serial, mimes), Release, Request(mime) -> data), `.Audio` + `AudioOutListener`
(Init/Fini/SetEnabled/SetVolume/Write) + `AudioInListener` (Read), `.Chardev` (Register,
SendBreak). The Rust side mirrors this in `qd:qemu-display/src/*.rs` (console_listener,
keyboard, mouse, clipboard, audio, chardev; MIT; zbus 6.2 with the `p2p` feature,
`qd:Cargo.toml`).

**B2. Which scanout kinds exist on macOS.** Server side (`qemu-11.1:ui/dbus-listener.c`):
the Unix.Map shared-memory path is compiled for every non-Windows host (`:536-572`
`dbus_scanout_map` calls `..._unix_map_call_scanout_map_sync` with the surface's
`share_handle`; `:831-839` `UpdateMap`; `:1138` the proxy). DMABUF is `CONFIG_GBM` only
(`qemu-10.1:ui/dbus-listener.c:212-260, 291-405`), i.e. Linux. The D3D11 shared-texture
path is `WIN32 && CONFIG_OPENGL` (`:462-526`). **There is no GPU-texture scanout kind for
macOS**; that is the IOSurface patch (section 4.2). The shared memory behind Unix.Map comes
from `qemu_pixman_image_new_shareable` -> `qemu_memfd_alloc`, which on a host without
memfd falls back to `mkstemp` + `unlink` + `ftruncate` + `mmap(MAP_SHARED)` in `$TMPDIR`
(`qemu-10.1:util/memfd.c:108-131`), and every virtio-gpu 2D resource is allocated that way
(`qemu-10.1:hw/display/virtio-gpu.c:287-296`; the scanout surface inherits the handle at
`:672`). So on macOS the guest's scanout resource is an fd the app can `mmap` directly:
one GPU upload (or one memcpy into an IOSurface) per damage rect, no pixel bytes on the
bus.

**B3. p2p mode on macOS needs no bus daemon.** `-display dbus,p2p=on` makes QEMU wait for
`add_client` (`qemu-10.1:ui/dbus.c:206-208` "wait for dbus_display_add_client()"); the
client is attached by QMP `getfd` (an fd passed over the QMP Unix socket with SCM_RIGHTS)
+ `add_client protocol=@dbus-display fdname=...` (`qemu-11.1:qemu-options.hx:2311`:
"p2p=yes|no : Use peer-to-peer connection, accepted via QMP add_client"). QEMU then speaks
D-Bus as the authentication SERVER on that socket, anonymous auth allowed
(`qemu-10.1:ui/dbus.c:286-335`). The qemu-display crate does exactly this with a
`UnixStream::pair()` and `zbus::connection::Builder::unix_stream(p1).p2p()`
(`qd:qemu-display/src/display.rs:134-205`); its Unix branch leaves the SCM_RIGHTS send as a
FIXME, which is a few lines of `sendmsg`. `addr=` instead connects QEMU to a given bus
address; neither needs a session bus (`dbus.c:209-215`).

**B4. Resize, HiDPI and refresh rate ride SetUIInfo -> EDID.** virtio-gpu generates the
EDID from `req_state[scanout].{width_mm,height_mm,refresh_rate}`
(`qemu-11.1:hw/display/virtio-gpu-base.c:63-79`), which `SetUIInfo` fills (`:111-115`) and
then raises `VIRTIO_GPU_EVENT_DISPLAY` (`:124`). The guest derives its scale from the EDID
millimetres (`tree:docs/HALCYON-SCALE.md:51-57, 85-97`: QEMU's default EDID reads 100 DPI,
so the guest snaps to 100%). So the app sets `width_mm = width_px * 25.4 / (96 * scale)`
and the guest's own scale machinery does the rest. For a large mode the millimetres reach the
guest as whole centimetres only: told no rate, QEMU takes 75 Hz, and gives the EDID no detailed
timing when a side is 4096 pixels or more or the pixel clock would pass 655.36 MHz
(`qemu-11.1:hw/display/edid-generate.c:390, 417-420, 473-474, 500-505`), which is from 6.25
megapixels; the base block's centimetres are cut, not rounded, and the mode is in an extension
block. The guest's rule still gives the Mac's scale there (found by audit round 3 on the app,
2026-11-11; `macrunner/app`'s unit test runs the guest's own `scale.rs` over it). The D-Bus `SetUIInfo` has NO refresh_rate
argument (xml:94-101); UTM carries a QEMU patch adding a `refresh_rate` device property
(mHz) for displays that report none (`utm:patches/qemu-10.0.12-utm.patch:4464-4486`), the
precedent for telling the guest 120 Hz on ProMotion.

**B5. The guest side as it was read on 2026-11-10 (the next paragraph is what was built
from it; line numbers are that day's).** Lictor owns virtio-gpu
(`tree:usr/lictor/src/backend/gpu.rs`): `read_display_info` at boot (~2840),
`query_display_info` only on `mode auto` (~2941, from `backend/device.rs:257`),
`parse_edid_mm` (~2930). A host resize raised the config-change event, which Lictor treated
as stale-wake noise ("an interrupt-ish train from host window resizes", `gpu.rs:448-462`)
and did not re-probe; nothing in `kernel/` or `usr/` read `events_read` for that bit.
halcyond already relayouts live from the compositor's display info
(`usr/halcyond/src/main.rs:584-606`). Live resize was therefore Lictor treating
`VIRTIO_GPU_EVENT_DISPLAY` like `mode auto` (re-probe + EDID re-read + `events_clear`) and
propagating the geometry. Lictor was co-owned by Astra via `docs/handoffs/`, so at that
reading it was a coordination item, not a unilateral edit.

**B5, as built (2026-11-11; the operator, with Astra away: agents may change Lictor, and
leave her a note, `docs/handoffs/050`).** Lictor takes the device's events and counts the
display ones: on the interrupt line the ISR byte's configuration bit says when to look; on
MSI-X the configuration interrupt shares the queues' one vector, so `events_read` is read
once for each interrupt ticket. Each is cleared as it is read. The count goes out on every
reply the broker makes (`Stats.display_events`), so the compositor, which asks the broker
something on every pass, needs no new wake. tapestryd follows a change of the count once it
has stood 150 ms: it asks for the display's size and takes the mode fitted to it, then the
EDID, then the scale (`docs/AURORA-CONFIG.md` 3.4, amended the same day). The fitted mode is
the host's size, or that size over or times a whole number, the first that is within the
mode's bounds and whose screen and full-screen surface can be allocated; the same rule
gives the first mode at boot. An event whose asking finds the device stalled waits for it
to answer; an asking that was made and failed is made again, six times at most; and after a
scanout command that the device did not answer, the compositor's pass binds the screen again
(or has the one client shown draw, whose present binds) for as long as the device is live,
and where the display is composed repaints and pushes everything again. Lictor's own trusted screen is made once, at boot, by the same rule against its
own limits (800x720 at least, 4096x2160 pixels at most), and no longer fails for a host of
another size. An explicit `mode W H` pins the mode until a `mode auto` that is accepted.

**B6. Frame pacing API.** `NSView.displayLink(target:selector:)` returns a `CADisplayLink`
"in-sync with the display the view is on", macOS 14+ (Apple docs JSON, fetched 2026-11-10).
`CVDisplayLink` is deprecated: `SDK:CoreVideo.framework/Headers/CVDisplayLink.h:51`
`API_DEPRECATED_BEGIN("use NSView.displayLink(target:selector:), NSWindow.displayLink...,
or NSScreen.displayLink... ", macos(10.4, 15.0))`. CADisplayLink follows the view's screen,
so a window dragged to a 120 Hz display re-paces itself; the guest's EDID rate is a
separate, static claim (B4).

**B7. IOSurface crossing processes.** `SDK:IOSurface.framework/Headers/IOSurfaceAPI.h:27,30`:
`IOSurfaceCreateXPCObject` / `IOSurfaceLookupFromXPCObject`, macOS 10.7+;
`IOSurfaceRef.h:340-346`: `IOSurfaceCreateMachPort` / `IOSurfaceLookupFromMachPort`.
`IOSurfaceRef.h:101`: `kIOSurfaceIsGlobal` is `API_DEPRECATED("Global surfaces are
insecure", macos(10.6,10.11))`. UTM nevertheless uses the deprecated global path: its QEMU
patch creates the surface with `kIOSurfaceIsGlobal = true`
(`utm:patches/qemu-10.0.12-utm.patch:369`), sends `IOSurfaceGetID` (`:423`) through the
SPICE scanout fd, and CocoaSpice does `IOSurfaceLookup(id)`
(`cocoaspice:Sources/CocoaSpice/CSDisplay.m:474-480`). It works in shipping UTM 5.0.8
(2026-10-17) but is deprecated and any process can look up a global surface. D-Bus carries
fds, not Mach ports, so the IOSurface must cross on an XPC/Mach channel (section 4.1) or
by global ID.

### 3.3 3D on macOS (question C)

**C1. Stock QEMU cannot do GL on macOS.** `egl_init()` has three branches: `WIN32` (ANGLE
D3D), `CONFIG_GBM` (Linux), else `"egl: not available on this platform"`
(`qemu-10.1:ui/egl-helpers.c:702-730`; unchanged in 11.1, `:729`). `virtio-gpu-gl*` is
compiled only `if virgl.found() and opengl.found()` (`hw/display/meson.build:79-82, 102-105`)
and `opengl` means epoxy with `epoxy/egl.h` (`meson.build:1792-1799`). `-display
dbus,gl=on` goes through the same `egl_init`. Measured on the M2: Homebrew QEMU 10.0.2
offers `virtio-gpu-pci`/`-device` only, no `-gl`, displays `none curses cocoa dbus`.
`cocoa.m` has no `display_opengl`/GL path at all (grep in 11.1: none).

**C2. UTM's virgl recipe (what ships today).** Dependencies (`utm:patches/sources`): QEMU
`v10.0.12-utm` (utmapp/qemu release tarball), ANGLE built from utmapp/WebKit
`Source/ThirdParty/ANGLE` with `xcodebuild archive -scheme ANGLE`
(`utm:scripts/build_dependencies.sh:712-729`), libepoxy fork `bf98587` built `-Degl=yes
-Dglx=no` (`:790`), virglrenderer fork `b6c4d36e` built `-Dvenus=true -Dneptune=true
-Dvulkan-dload=false -Drender-server-mode=process|thread` (`:796-800`), MoltenVK fork
`b5680e3`, Vulkan-Loader fork. UTM's QEMU patch (171 KB, 17 subjects) touches
`ui/spice-display-metal.m` (IOSurface-backed scanout textures through
`EGL_IOSURFACE_PLANE_ANGLE` / `EGL_TEXTURE_INTERNAL_FORMAT_ANGLE`, `:311-326`),
`hw/display/virtio-gpu-{gl,virgl,base,rutabaga}.c` (async fencing incl. on the render
server; "don't stall the control queue behind a blob"; deferred unref; refresh_rate),
`target/arm/hvf/hvf.c` (in-kernel GICv3 pre-upstream, a full PMUv3, PMCCNTR without BQL,
**"fix lost interrupt delivery during WFI"** -- a `cpus_kick_thread` / `hvf_wait_for_ipi`
race that "stalls guest interrupts indefinitely", `:124-150`), `hw/arm/virt.c` ("shrink the
high PCIe MMIO window to fit small PA spaces" -- on a 36-bit IPA host the 512 GiB high
window did not fit and large 64-bit BARs such as virtio-gpu hostmem were unusable,
`:552-575`), `ui/cocoa.m`, `hw/display/apple-gfx.m` (macOS 27 SDK). Release notes: v5.0.0
(2026-01-11) added Venus (Vulkan 1.3 for Linux guests) and an "Apple Core OpenGL" backend
giving OpenGL 4.1 on macOS only (no Vulkan); v5.0.2: KosmicKrisp WIP, MoltenVK recommended;
v5.0.6: minimum macOS 12, KosmicKrisp requires macOS 26; v5.0.8 (2026-10-17): updated
virglrenderer/MoltenVK/DXMT. So UTM has THREE host GL/Vulkan routes: ANGLE-EGL (GLES on
Metal), Apple CoreGL (desktop GL 4.1, deprecated API), and Venus on a Vulkan-on-Metal ICD.

**C3. Upstream virglrenderer now supports macOS hosts, including Venus.**
`virgl:meson.build:58` `with_host_darwin`; `:311-313` EGL accepted on darwin/windows
without GBM; `:371-376, 400-407` Venus on darwin adds Objective-C,
`-DVK_USE_PLATFORM_METAL_EXT -DVK_ENABLE_BETA_EXTENSIONS` and the Metal + Foundation
frameworks; `src/meson.build:234` `venus/vkr_metal_helpers.m` (MIT, 2026);
`src/venus/vkr_device_memory.c:355-366`: when the ICD has `VK_EXT_external_memory_metal`
and no `VK_KHR_external_memory_fd`, host-visible memory is allocated as shm and imported as
an `MTLBuffer` (`VK_EXTERNAL_MEMORY_HANDLE_TYPE_MTLBUFFER_BIT_EXT`) -- which is how blob /
hostmem mapping works without dma-buf; `server/render_socket.c` has `__APPLE__` branches
(fd passing to the render server). `virgl:COPYING`: MIT. The `neptune` option (D3D11/D3D12
virtualization) exists only in UTM's fork (`meson_options.txt` of `b6c4d36e`, fetched).

**C4. The Vulkan-on-Metal ICDs.** MoltenVK (docs fetched 2026-11-10): "a layered
implementation of Vulkan 1.4", runtime macOS 12.0+, extensions include
`VK_KHR_external_memory`, `VK_KHR_external_semaphore`, `VK_KHR_external_fence`,
`VK_EXT_external_memory_host`, `VK_EXT_external_memory_metal`; **`VK_KHR_external_memory_fd`
does not appear** (hence C3's MTLBuffer path). KosmicKrisp (Mesa docs,
docs.mesa3d.org/drivers/kosmickrisp.html): "a Vulkan conformant implementation for macOS on
Apple Silicon hardware", "implemented on top of Metal 4, which requires macOS 26 and up",
built with `-Dplatforms=macos -Dvulkan-drivers=kosmickrisp`; LunarG: Vulkan 1.3 CTS
conformance (2025), developed for Google "to accelerate the Android emulator on macOS";
upstream in Mesa 26.0; Phoronix reports Vulkan 1.4 conformance (XDC 2026) and MoltenVK
feature parity work (Mesa 26.1-devel). UTM 5.0.6 ships both, KosmicKrisp gated to
macOS 26.

**C5. gfxstream / rutabaga.** QEMU's `virtio-gpu-rutabaga` device depends only on
`rutabaga_gfx_ffi` with no host-OS gate (`qemu-10.1:meson.build:1408-1412`,
`hw/display/meson.build:86-90, 108-112`). gfxstream is the Android Emulator's host renderer
(GLES via ANGLE, Vulkan via a Vulkan-on-Metal ICD -- KosmicKrisp was built for exactly
that, C4); AOSP/Fuchsia commits show a macOS surface path and MoltenVK bring-up.
**UNVERIFIED: rutabaga_gfx + gfxstream building and running under QEMU on a macOS host**
(the crosvm/Mesa READMEs were unreachable: 404 / Anubis). What settles it: build
`rutabaga_gfx_ffi` with the gfxstream feature on the M2 and realise
`-device virtio-gpu-rutabaga` (M-5 in section 9). It would also require a gfxstream GUEST
driver (Mesa's gfxstream Vulkan ICD), which Thylacine's native GPU stack does not have --
the guest speaks virgl (and Venus by design, `tree:docs/GPU-DESIGN.md` 4.5.5).

**C6. Thylacine's guest GPU stack is virgl GL today, Venus tomorrow.** The Warp-C arc
composes on the compositor's own virgl context (`GPU-DESIGN.md` 4.5.11-4.5.13, measured on
thyla-pi; `tree:docs/GPU-DESIGN.md:1396-1480`: the CPU path is PERMANENT and the composed
path is gated on the negotiated `VIRTIO_GPU_F_VIRGL`). Venus is designed (4.5.5) and its
host side verified on two Linux hosts (`GPU-DESIGN.md` 9.1, capset id=4). So a macOS host
that offers virgl GL accelerates the guest NOW; Venus needs the guest client first.

**C7. Scripture position.** `tree:docs/ARCHITECTURE.md:5793` (I-45): guest-exposure half
ENFORCED; host half on virgl/Venus "RESERVED-NOT-ENFORCED ... the host is documented as
TRUSTED, see GPU-DESIGN 9.2". `GPU-DESIGN.md:3002-3023` (9.2): virgl's GL path runs
in-process in QEMU, unsandboxed, ~60 kLOC of guest-facing C with a TGSI text parser, no
fuzzing, CVE history; acceptable because "we are the guest *and* we control the host, on a
development machine. It becomes load-bearing the moment Thylacine is shipped as an untrusted
guest, or runs untrusted guest code with GL access -- at which point this decision must be
revisited." Shipping a Mac app that runs the USER's own Thylacine does not make the guest
untrusted to its owner; it does make the host-half components (ANGLE, MoltenVK/KosmicKrisp,
the render server, our patches) part of the trusted half, and it fires the "untrusted guest
code with GL access" clause the day the guest browser gets GL. See section 7.

### 3.4 HVF across Mac generations (question D)

**D1. The in-kernel GICv3 is MERGED and the hardware works on the M2.** QEMU v11.1.3 has
`hw/intc/arm_gicv3_hvf.c` (`qemu-11.1:hw/intc/meson.build`: `specific_ss.add(when:
['CONFIG_HVF', 'CONFIG_ARM_GICV3'], if_true: files('arm_gicv3_hvf.c'))`), creates the
Apple vGIC with `hv_gic_config_set_distributor_base(cfg, 0x08000000)` /
`..._redistributor_base(cfg, 0x080A0000)` / `hv_gic_create` under `__builtin_available(macOS
15.0)` (`target/arm/hvf/hvf.c:1350-1360`), and the vGIC has full vmstate save/restore
(`arm_gicv3_hvf.c:785-811`). `hw/arm/virt.c:2717-2724`: under HVF, GICv2 is offered only
WITHOUT the in-kernel irqchip and GICv3 WITH it; `:2800-2802` "ITS not supported on HVF
when using the hardware vGIC" (MSIs come from GICv2m, `:2771` -- with the default `its=auto`;
measured: `its=off` removes the MSI controller altogether and PCI falls back to INTx); `:4111-4118`
+ `:4449-4457`: machine types `virt-11.0` and older default to NO in-kernel irqchip, `virt`
(= `virt-11.1`) defaults to it. Measured on the M2, 2026-11-10: `hv_gic_create` with those
bases returned rc=0 and `GICD_TYPER = 0x0478001f` (ITLinesNumber 31 -> 1024 INTIDs, IDbits
16). Homebrew's 10.0.2 imports no `hv_gic_*` symbol (measured).

**D1a. "HVF cannot do GICv3 here" was a guest bug (measured 2026-11-10, M-1; this replaces
the draft's reading that the limit was QEMU's emulated distributor).** With QEMU 11.1.3
and Apple's vGIC the guest still died at GIC bring-up on `assert(isv)`
(`target/arm/hvf/hvf.c:2447`), three boots of three. QEMU's `hvf_data_abort` trace shows
exactly one abort without a syndrome in such a boot: a write at IPA `0x08000c0c`,
`GICD_ICFGR`, on 11.1.3 and on stock 10.0.2 alike. The kernel's `dist_init` loop had
compiled to a post-indexed store (`str wzr, [x10], #0x8`), and ARM gives a hypervisor a
valid syndrome only for a load or store of one general register with no writeback. The
kernel's device accesses now all take the fixed form of `arch/arm64/mmio.h`. With that
fix: stock QEMU 10.0.2 under HVF runs the suite green with GICv3 and the emulated ITS
(2442/0), so the fleet's "HVF means GICv2" is no longer forced; QEMU 11.1.3 refuses GICv2
under HVF unless `kernel-irqchip=off` (`virt.c:2717-2724`; with it off, the suite is green
there too), and with the in-kernel GICv3 the kernel boots and a whole kernel-suite boot
makes 318,344 trapped device accesses, none without a syndrome. Apple's vGIC implements
every INTID (1020), which one kernel test had assumed no controller does. Final build
(1abdae4194c9c021, with that test corrected): QEMU 11.1.3 with the in-kernel GICv3 runs the
WHOLE suite green, 2442/0, four boots of four (three with `its=off`, one with `its=auto`); one of those boots with the trace on made 1,350,398 trapped device
accesses, kernel and userspace drivers together, none without a syndrome. **The machine
line is `-machine virt,gic-version=3` with `its` left at `auto`:** the guest then finds a
GICv2m frame (`gic-msi: v2m first=80 count=64`) and MSIs work; with `its=off` it finds no
MSI controller and every PCI function shares INTx lines. The patch series (Mohamed Mediouni, v1 2025-07 to v20
2026-03-16) carried a known macOS 15 build trap: `HV_SYS_REG_CNTHCTL_EL2` needs the
`macOS 15.0` guard when the deployment target is lower.

**D2. Nested virtualisation.** `hv_vm_config_get_el2_supported` /
`hv_vm_config_set_el2_enabled` are `API_AVAILABLE(macos(15.0))`
(`SDK:Hypervisor.framework/Headers/hv_vm_config.h`); QEMU 11.1 enables it via
`hvf_nested_virt_enable` (`virt.c:3297`, `hvf.c:1311-1345`) and then sets
`ARM_FEATURE_EL2` (`hvf.c:1168-1169`). Measured on the M2: `el2_supported = false`. The
series author: M3 and later only; the macOS 26.3 implementation is nVHE-only. Not needed by
Thylacine (no nested guests); listed for the matrix.

**D3. SME.** `hv_sme_config_get_max_svl_bytes` is `macos(15.2)` (`SDK:hv_sme_config.h`);
QEMU 11.1 reads `ID_AA64SMFR0`/`ID_AA64ZFR0` when `hvf_arm_sme2_supported()` under
`macOS 15.2` (`hvf.c:1177-1190`) and saves/restores ZT0 (`:626, 701`), and masks SME under
nested virt (`:1228-1230`). 10.1 masked SME entirely with the comment "on the M4 there is
SME but not SVE" (`qemu-10.1:target/arm/hvf/hvf.c:908-919`). Measured on the M2: no SME
(the config call fails). A guest must not assume SVE from SME, nor SME at all.

**D4. What `-cpu host` exposes.** QEMU reads `ID_AA64PFR0/1, DFR0/1, ISAR0/1, MMFR0/1/2`
and `MIDR` from a scratch vCPU (`qemu-10.1:hvf.c:863-903`; "Add ID_AA64ISAR2_EL1 here when
HVF supports it"), clamps `PARange` to the VM's IPA size, sets `reset_sctlr =
0x30100180`. PMU: with `kernel-irqchip=on` QEMU forces `ID_AA64DFR0.PMUVer = 1` and the OS
provides a cycles-counter-only PMU; with it off, PMUVer = 0 and QEMU "emulates" a
time-derived cycle counter (`qemu-11.1:hvf.c:1210-1227`). MTE: refused -- "mach-virt: hvf
does not support providing MTE to the guest CPU" (`virt.c:3017-3020`). Measured on the M2
(macOS 26.4, `aux-gate/macrunner/probe`): `MIDR 0x610f0000`, `ID_AA64PFR0 0x1101000011110011`,
**`ID_AA64PFR1 0x0`**, `ISAR0 0x0221100110212120`, `ISAR1 0x0000111110211402`, `MMFR0
0x000010000f100001`, `MMFR1 0x11212000`, `MMFR2 0x1001001100001011`, `DFR0 0x10305006`. So
a guest under HVF on the M2 has LSE and PAC and **no BTI** (PFR1.BT = 0; the boot banner
reads `features: PAC,LSE,CRC32`), no MTE, no RNDR (the kernel seeds from virtio-rng). The
tree's earlier "Apple cores: LSE+PAC+BTI" (`docs/TOOLING.md`) was wrong and is corrected.
**UNVERIFIED per generation** (M1 vs M3 vs M4 vs M5 feature words): the probe prints them;
the public sources I found give ISA levels only (M1 ARMv8.5-A; M4 ARMv9.2-A with SME2, no
SVE, "flagged as 8.7-A by LLVM").

**D5. IPA size and memory map.** `hv_vm_config_get_max_ipa_size` /
`set_ipa_size` are `macos(13.0)`. Measured on the M2: max IPA 36 bits (64 GiB), default
36; `hv_vm_get_max_vcpu_count` = 64. The patch-series discussion mentions a 40-bit maximum
on some macOS 15 systems -- chip-dependent, so measure per Mac. QEMU sizes the virt memmap
from `hvf_get_physical_address_range()` (`qemu-11.1:virt.c:2898-2901`) and disables each
high region that does not fit (`virt_set_high_memmap`, `:2493-2516`): on a 36-bit host the
512 GiB high PCIe window is dropped, so a virtio-gpu `hostmem` BAR of any size has no home
-- the exact problem UTM's "shrink the high PCIe MMIO window" patch fixes (C2). Blob /
hostmem resources on the M2 therefore need that patch (or `hostmem=0` -- no mapped blobs).
The guest reads the same limit: `mmu_pa_bits()` is `ID_AA64MMFR0_EL1.PARange` capped at 40,
and a device claim or a user leaf past it is refused. Before that bound the kernel assumed
40 bits, and the first touch of a leaf above 64 GiB was an address size fault (measured,
`aux-gate/macrunner/m7`: ESR `0x96000003`). A BAR the fork places must stay under it.

**D6. Host pages are 16 KiB.** `qemu-10.1:accel/hvf/hvf-all.c:99-115`: a RAM section not
aligned to `qemu_real_host_page_size()` "can not map as RAM" (it becomes MMIO-trapped).
Stage-2 is 16 KiB-granular; the GUEST's stage-1 granule is its own choice, and Thylacine
has run its 4 KiB kernel under HVF as the default dev loop since 2026-06
(`tree:docs/TOOLING.md:72`). Guest-visible consequences: RAM base/size must stay 16 KiB
aligned (QEMU does this), and any memory the guest shares with the host at page
granularity (blobs, the D-Bus map) is 16 KiB-granular on the host side.

**D7. Timer.** HVF virtualises CNTV; QEMU's HVF code includes WFI handling with a
timed `pselect` and the IPI kick path, where UTM found and fixed a lost-kick race
("fix lost interrupt delivery during WFI", C2). Host sleep stops the vCPUs; what the guest
counter does across a Mac sleep is UNVERIFIED (M-10).

**D8. Intel Macs.** HVF on x86-64 cannot run an ARM64 guest; only TCG can. Apple said at
WWDC 2025 that macOS 26 Tahoe is the last major macOS for Intel, supporting four models
(2019 Mac Pro, 2019 16" MBP, 2020 4-port 13" MBP, 2020 27" iMac). A universal build would
run the guest under TCG at a fraction of HVF speed. QEMU's platform policy: "the most recent
major version at all times for up to five years ... previous major version ... dropped 2
years after the new major version" (`qemu-10.1:docs/about/build-platforms.rst`).

**D9. Minimum macOS.** The in-kernel GIC needs macOS 15.0; SME needs 15.2; QEMU 11.1
guards both with `__builtin_available` so a 12+ deployment target still builds and falls
back to the emulated GICv2 (D1). UTM's floor is macOS 12 (v5.0.6 notes). The Sequoia
Gatekeeper flow the operator chose (P2) exists from macOS 15. KosmicKrisp needs macOS 26.

### 3.5 Host integration (question E)

**E1. Transports available on a macOS QEMU.** virtio-9p local export: supported on
macOS (`qemu-10.1:meson.build:2394-2400` requires Linux or macOS + `pthread_fchdir_np`;
`hw/9pfs/9p-util-darwin.c`), and the dev loop's launcher passes it (`tree:tools/run-vm.sh:497-501`
`-virtfs local,...,mount_tag=host0,security_model=none`), though nothing in the guest drives or
mounts that share yet (read 2026-11-13: no guest virtio-9p transport; TOOLING.md section 4 is its
design). virtio-serial / virtconsole /
virtserialport: present (measured on the M2 device list). vhost-user (hence virtiofs /
vhost-user-fs) and vhost-kernel: Linux only (`meson.build:230-238`); vsock needs vhost ->
**no vsock on a macOS host** (measured: no vhost-* devices). passt: Linux only
(`meson.build:1289`). The guest has NO virtio-serial driver today (grep of `tree:kernel`
and `tree:usr` for `VIRTIO_ID_CONSOLE|virtio-serial|virtio-console`: none). The guest
already speaks 9P over a byte stream it holds: `SYS_ATTACH_9P` runs Tversion and Tattach
over a PAIR OF PIPES (`tree:kernel/syscall.c:2648-2651`,
`sys_attach_9p_ends_are_pipes`: both ends must be `devpipe`) and returns a root Spoor,
which `SYS_MOUNT` grafts into the namespace (`tree:kernel/syscall.c:9127-9146`;
`tree:usr/lib/libthyla-rs/src/territory.rs:177` is the wrapper). So a driver that owns
the port and relays its bytes to a pipe pair gives the session a 9P tree with no new
kernel interface. Drivers are userspace Procs under a warden allowance
(`tree:docs/ROADMAP.md` 3.5; I-34); only the VirtIO transport core is in the kernel
(`tree:kernel/virtio.c`, `virtio_pci.c`).

**E2. Networking.** `-netdev user` (libslirp) works unprivileged; `vmnet-host/-shared/
-bridged` exist on darwin (`qemu-10.1:net/vmnet-*.m`) but `com.apple.vm.networking` is
"restricted to developers of virtualization software. To request this entitlement, contact
your Apple representative" and is "required to use the vmnet APIs" without root (Apple docs
JSON, macOS 10.10+). UTM's unsigned variant drops it (A2). So: slirp, with `hostfwd` for
inbound ports.

**E3. Audio.** Measured on the M2: QEMU audio drivers `none coreaudio dbus wav`; the guest
drives virtio-sound. Either the helper plays through `-audiodev coreaudio` directly, or
`-audiodev dbus` streams to the app over `org.qemu.Display1.AudioOutListener` (B1) and the
app plays via CoreAudio.

**E4. Suspend / snapshot.** The HVF vGIC has vmstate (D1), and `migrate "file:..."` with an
`-incoming` restore works under it (measured 2026-12-25, M-10). Two devices stand in the way.
QEMU 11.1.4 marks virtio-sound as a device that cannot be saved; patches 0012 to 0026 end that (4.6).
And virtio-gpu adds a migration blocker as soon as it has virgl, in every QEMU there is: a
machine with OpenGL cannot be saved. The state has to be paired with the disk image as it was.

**E5. Disk image.** The pool image is sparse (5 GB apparent, 906 MB real) and must be
copied with `cp -c` (`tree:docs/GPU-HOST-SETUP.md:43-47`); `clonefile(2)` on APFS gives an
instant, space-sharing per-user copy of the shipped template.

**E6. Clipboard ownership.** `tree:docs/HALCYON-INTERACTION.md:25-27` lists "host/guest
clipboard synchronization" outside that tranche; halcyond holds the session clipboard
(`:56`) and the corona arc owns it. The host
bridge must therefore surface the Mac pasteboard as a FILE the session clipboard broker
chooses to read/write (a `/mnt/mac/snarf` file + a change counter), never as a second
clipboard. QEMU's own `org.qemu.Display1.Clipboard` (B1) is a third option that bypasses the
guest's broker and is NOT recommended.

### 3.6 Packaging (question E, continued)

**P1. Ad-hoc signing.** On Apple silicon every native executable must be signed (ad-hoc
suffices), and the entitlement must be in the signature of the process calling
Hypervisor (A4, measured). `codesign --force --sign - --entitlements helper.entitlements`
on the helper; `--sign -` on the app; no hardened runtime (an ad-hoc app with Library
Validation may refuse to load differently-signed frameworks -- Sparkle's docs warn exactly
that for ad-hoc signatures).

**P2. Gatekeeper on macOS 15+.** Apple (2024-08-06): "In macOS Sequoia, users will no
longer be able to Control-click to override Gatekeeper ... They'll need to visit System
Settings > Privacy & Security". Apple support 102445: open the app once, then Privacy &
Security > "Open Anyway", confirm; the app is then saved as an exception. The assessment is
triggered by the `com.apple.quarantine` xattr the browser puts on the DMG and its contents.

**P3. Updates.** Sparkle 2 (sparkle-project.org/documentation): Developer ID is "if
possible", not required; update archives are signed with an EdDSA (ed25519) key
(`SUPublicEDKey` in Info.plist); signed feeds since 2.9. `Sparkle/SUFileManager.m`
(`2.x` branch) implements `releaseItemFromQuarantineAtRootURL:` which removes the
`com.apple.quarantine` xattr from every file of the installed update, so an update does not
re-trigger the P2 flow. **UNVERIFIED:** whether macOS 13+'s "App Management" privacy
prompt fires when an ad-hoc-signed app replaces its own bundle (M-7). Alternative: a
20-line in-app updater (download DMG, EdDSA-verify, swap bundle, strip quarantine).

**P4. Size.** Homebrew's `qemu-system-aarch64` 10.0.2 is 28.8 MB; its Homebrew dylibs
(glib, gio, gobject, gmodule, pixman, gnutls, libslirp, libpng, jpeg-turbo, zstd, snappy,
lzo, capstone, fdt, ncurses, libusb, libssh, vde) total 14.5 MiB (`otool -L` + `stat`);
`share/qemu` is 315 MB of firmware/ROMs that a `-kernel` direct boot does not need. A
single-target fork with only the backends we use (no gnutls/ssh/usb/vde/capstone) lands
around 40-60 MB of code plus ANGLE (~10 MB) plus MoltenVK/KosmicKrisp (~10-30 MB), plus the
guest images (kernel ELF, ramfs, a ~906 MB real / 5 GB sparse pool). DMG with APFS/
compression: budget ~1 GB; UNVERIFIED until built (M-12: the app with its guest came to 283 MB).

### 3.7 The Rust app (question F)

**R1. Crates (crates.io, fetched 2026-11-10).** `objc2-app-kit` 0.3.2, `objc2-metal` 0.3.2,
`objc2-io-surface` 0.3.2 (all 2025-10-04; the objc2 family also covers Foundation incl.
`NSXPCConnection` behind a feature, QuartzCore/`CAMetalLayer`, CoreVideo); `zbus` 6.2.1
(2026-11-01, `p2p` feature, fds as `zvariant::Fd`); `winit` 0.30.13 stable / 0.31.0-beta.4
(2026-10-24); `qemu-display` 0.2 (MIT, zbus 6.2, in the workspace at `qd:`; its GTK widget
`qemu-rdw` is parked pending a zbus 6 port). Host toolchain measured: rustc/cargo 1.97.1
with `aarch64-apple-darwin` + `aarch64-unknown-none`. XPC: no maintained high-level crate
(`xpc-connection` 2020, `xpc-sys` 0.4.2 2023); the libxpc C API (`xpc_connection_create`,
`xpc_fd_create`, `IOSurfaceLookupFromXPCObject`) is a few `extern "C"` declarations, or
`NSXPCConnection` via objc2-foundation.

**R2. Keyboard capture without Accessibility.** An active app's `NSEvent.addLocalMonitorForEvents`
sees every key event the system does not reserve; UTM uses it (`utm:Platform/macOS/Display/
VMDisplayQemuMetalWindowController.swift:142`, `handleCaptureKeys` `:645-667`: when the
pointer is captured all keys go to the guest; a Cmd key-up is forwarded because "macOS
doesn't like to send Cmd+KeyUp") and `CGAssociateMouseAndMouseCursorPosition(0)` for pointer
capture (`VMMetalView.swift:343`). System-reserved chords (Cmd-Tab, Cmd-H, Cmd-Shift-Q,
Force Quit) are disabled, without any permission, by `NSApplication.presentationOptions`:
`disableProcessSwitching` = "The process switching user interface (Command + Tab to cycle
through apps) is disabled" (macOS 10.6+, Apple docs JSON), plus `disableHideApplication`,
`disableForceQuit`, `disableSessionTermination`; these are kiosk options that work in
fullscreen (UTM toggles `presentationOptions` around its fullscreen space,
`VMDisplayWindow.swift:180-184`). QEMU's cocoa `full-grab=on` is a `CGEventTapCreate(
kCGHIDEventTap, ...)` (`qemu-10.1:ui/cocoa.m:744`) and needs Input Monitoring/Accessibility
-- the tree records "macOS asks once for Accessibility permission for QEMU"
(`tree:tools/run-vm.sh:417-428`). Spotlight (Cmd-Space) and screenshot chords stay with the
system unless the user grants that permission (optional "full grab" setting). (As built the app asks
for no permission: a switch in the View menu has macOS leave them alone, M-9.)

### 3.8 The HVF-only user-facing bugs in the tree

**H1. freeze-172 / flood-174** (`tree:tools/interactive/freeze-172.exp:1-12`,
`flood-174.exp:1-10`): both were GUEST bugs on the serial path (PL011 ICR cleared after the
FIFO drain; the 256-byte cons ring dropping under a flood), both FIXED; the scenarios are
pinned to TCG because TCG's serialised vCPU makes the burst deterministic. Under HVF a key
held for 10 s and floods of 300 arrows lose nothing (M-2). The product's keyboard is
virtio-input, not PL011, and there the twin was "keys are lost behind a client's GPU queue":
Lictor's one thread drained the input eventq once per serve pass, so a client with GPU work
queued delayed the drain, QEMU drops a whole report when the queue is full and tells nobody,
and a lost release leaves a key held and parks the seat. A deeper eventq did not end it
(thyla-pi 2026-11-05: 6 of 9 command lines whole behind a 60-deep chain). A thread of its own
for the input devices did (`usr/lictor/src/backend/intake.rs`, GPU-DESIGN 4.5.15). M-9 is
its measurement on the Mac.

**H2. nora's size.** nora asks the terminal how large it is and reads the answer. Under HVF the
answer comes in pieces, with the line quiet between them, and an editor that gave up at the
first quiet moment stayed at 80x24 and could read the rest as keys. FIXED in the guest
(2026-06-15, `usr/lib/kaua/src/{query,input}.rs`), and proven under HVF on 2026-12-25 (M-2,
`tools/interactive/nora-size.exp`). The Mac app shows nora in Halcyon's tiles, and there it had a
fault of its own: after a resize it took the console's size for the tile's (`nora-tile.exp`).

**H3. A QEMU-side HVF hang exists and UTM fixed it**: the WFI lost-kick race (C2) "stalls
guest interrupts indefinitely and hangs pause_all_vcpus() on guest reset". Read again in
11.1.4 (2026-12-22): the code UTM patched is gone. A vCPU in WFI now waits on its thread's
condition like any halted vCPU, with a timer for its virtual timer, and a kick signals that
condition. There is nothing to carry; re-run every "HVF wedges" repro on 11.1 all the same.

**H4. A guest access QEMU cannot decode kills the VM with no message** (found by M-1, D1a).
`hvf_handle_exception` has `assert(isv)` under a comment "TODO: ISV will be 0 for SIMD or
SVE accesses. Inject the exception into the guest" (`qemu-11.1:target/arm/hvf/hvf.c:2443-2447`),
and `assert(!s1ptw)` beside it. To the user of the app that is a window that vanishes. The
guest is fixed (D1a) and gated (`tools/check-mmio-forms.py`), but a product does not abort
on guest input. Route: a fork patch (4.6, patch 4) that injects an external data abort into
the guest, so the guest names its own faulting instruction (a `snare:` for userspace, an
extinction for the kernel), and says the PC and the IPA once in the machine's log.

---

## 4. Architecture (each piece cites the finding that forces it)

### 4.1 Process model: app + helper + render server

```
 Thylacine.app (Rust, GPLv3)                      Contents/XPCServices/
 +------------------------------+   XPC/Mach      +---------------------------+
 | AppKit window, Metal layer   |<--------------->| thylacine-vmm.xpc         |
 | menus, fullscreen, input     |  socketpair fd  |  = our QEMU fork, headless|
 | 9P server for /mnt/mac       |<--------------->|  -display dbus,p2p=on     |
 | D-Bus p2p client (zbus)      |  D-Bus p2p      |  -accel hvf, in-kernel GIC|
 | CoreAudio (optional)         |  QMP            |  hypervisor entitlement   |
 +------------------------------+  virtio-serial  +------------+--------------+
                                    (9P bytes)                 | fd/socket
                                                   +-----------v--------------+
                                                   | virgl render server      |
                                                   | (Venus; process mode)    |
                                                   +--------------------------+
```

- **One VM per helper process**, QEMU as a separate program (A3 forces it; A2 is the
  precedent). The helper is an XPC service bundled in the app so launchd owns its lifetime,
  Mach-capable messages flow natively (B7: `IOSurfaceCreateXPCObject`), and the entitlement
  sits on the helper binary (A4, P1). The app opens the connection, sends the VM config and
  a `socketpair` end (`xpc_fd_create`) that becomes the D-Bus p2p socket; the helper runs
  `qemu_init` with `-display dbus,p2p=on` and attaches that fd through the in-process
  equivalent of `add_client` (B3) -- a 10-line patch (`dbus_display_add_client(fd)` is
  already the function QMP calls) so no QMP round trip is needed; QMP stays on a second
  socketpair for `system_powerdown`, `screendump`, `migrate`.
- **Crash isolation and restart**: QEMU calls `exit()` and `abort()` freely
  (`qemu-10.1:system/main.c:55` `exit(status)`; `g_assert_not_reached`). In-process that
  kills the window; as a helper it is an XPC invalidation the app turns into a "Thylacine
  stopped (reason)" sheet with Restart. The render server crashing kills only 3D (UTM's
  QEMURenderServer precedent).
- **The guest side** (in-tree, GPLv3) speaks 9P to the app over a virtio-serial port
  (E1; section 4.4). No code is linked across the GPL boundary.
- Rejected: in-process dlopen (UTM-iOS style): GPLv2/GPLv3 incompatibility (A3) and no
  crash isolation. Plain `posix_spawn` child without XPC: needs the deprecated global
  IOSurface ID (B7) or `bootstrap_register` to cross a Mach port; vote M1 chose the XPC
  service from the start.

As built (2026-12-23):

- **One message starts a machine**: `argv`, QEMU's arguments with holes `@fd:NAME@`; `fds`,
  the descriptors that fill them; `log`, where QEMU's own words go. The reply has an
  `error` only when the message itself was refused; what QEMU makes of its arguments is in
  the log. The service has no protocol beyond this and the message below: QEMU's own command
  line is the interface, so what `tools/run-vm.sh` is tested with is what the app sends
  (`macrunner/app/test/machine.py` holds the two against each other). A process runs one
  machine and ends with it; launchd starts another process for the next one.
- **A second message is never answered** (`wait`), and the guest's speed rests on it. macOS
  runs a service in an app as "adaptive" (launchd.plist(5)): one that owes an answer to a
  message is run as the app that waits for it, and one that owes none is work in the
  background, on the slow cores alone, whatever quality of service its threads ask for and
  whatever transaction it has open. The first helper answered at once: after two minutes
  its guest had done a quarter of a start that takes the same QEMU 92 seconds as a plain
  program, and the helper as it is now 93, or 92 with the app hidden.
  While a machine runs the app also holds an activity (`NSProcessInfo`), so that macOS does
  not slow the two down when no window is in sight; the Mac may still go to sleep. Without it
  the same guest starts in 230 seconds instead of 95 when the app is hidden.
  The message counts for the connection that started the machine; any other one gets an
  error, and is owed nothing.
- **Three sockets are inherited**: the display (`-display dbus,p2p=on,fd=N`), the monitor,
  the guest's serial port. **The line to the Mac is not**: it is mended by connecting again
  (4.4), which an inherited socket cannot be, so QEMU listens for it at a path in a
  directory of mode 0700 that the app makes and removes. The app holds a lock on the
  directory while it is there; one that nobody holds is a killed app's, and the next start
  removes it.
- **Any program of the same user can be the guest's Mac.** That directory keeps other users
  out and nobody else. QEMU serves whoever connects first, so a program that connects
  before the app does, or once the app's connection has ended, would serve `/mnt/mac` and
  read what the guest copies. It reaches nothing by this that it could not reach before:
  the same program can read the pasteboard and the shared folders, and write the machine's
  images. So nothing checks who connects.
- **The monitor is read from its first line to its last**, by a thread. QEMU keeps what is
  not read, without a bound, and a guest decides how much there is to say.
- **A full disk pauses the machine.** The images are files that need room as the guest writes
  them. When the Mac has none QEMU stops the machine and keeps the write that failed. The
  app says so in a sheet, "Thylacine is paused", with Continue, which makes the same write
  again, and Quit. The guest knows nothing of it. That holds where the write itself is
  refused, as on the Mac's own disk. A file system that finds out at a flush that it has no
  room (a share may) is another matter: QEMU remembers a flush that failed for as long as it has
  the file open, and Continue pauses again at once, with room or without. The sheet that
  comes back within ten seconds says so: quit, and open Thylacine again.
- **The machine starts stopped** (`-S`). The app tells the guest's display the window's
  size and then lets the machine run, so that the guest's first mode is the window's.
- **What ends the helper**: the machine's end, the app's (QEMU then ends as for SIGTERM), or
  the app letting go of the connection. What the app makes of the machine's end is by
  QEMU's own word for it, the reason in the monitor's `SHUTDOWN` event: `guest-shutdown`
  closes the window; anything else, and silence, is the "Thylacine stopped" sheet, with the
  last line QEMU said and Restart. Quit works while a sheet is up.
- **The guest's console and QEMU's words are kept** in `~/Library/Logs/Thylacine`
  (`console.log`, `machine.log`), each under 4 MiB with one older file, readable by their
  owner alone. With `thylacine.display=gpu` the first holds the guest's log, which the screen does
  not show (`DISPLAY-MODES.md` 3.5), and of what programs write to the console only what comes before
  the first picture, the first login's prompt among it. An app that is started beside another one has its own (`console-2.log`). A run
  has files of its own once its display is there: the words of a start that failed are added
  to the last run's, so that trying again does not push out what a crash said. No log is
  worth a machine: one that cannot be made or written is said once on the standard error, and
  tried again. Nothing on the serial port is trusted: the machine has no serial SAK.
- **Quit shuts the guest down** (4.4), whoever asks: the menu, the Dock, the end of the Mac's
  session, SIGTERM, SIGINT and SIGHUP. A closed window saves the machine (4.8), and is a Quit only
  where nothing can be saved: the window stays then until the machine has
  ended. The machine's power is cut instead, by the monitor's `quit`, after which QEMU closes its
  disks: where the guest does not run (it is paused, or has ended), where a person says so, at a
  second signal, and at the end of a test's timed run.

### 4.2 Display path

**Alpha (stock QEMU behaviour): D-Bus Unix.Map.** The helper runs `-display dbus,p2p=on`
(no `gl`). The app registers a `Listener` whose `ScanoutMap(fd, offset, w, h, stride,
format)` mmaps the guest's 2D scanout resource (B2) and `UpdateMap(x,y,w,h)` marks damage;
on each CADisplayLink tick (B6) with pending damage the app uploads the dirty rects into
an IOSurface-backed `MTLTexture` and presents through a `CAMetalLayer` scaled to the view.
Keys go back over the monitor, as the pointer does (`input-send-event`, by qnum; amended
2026-12-23: this paragraph first said `Keyboard.Press/Release` on the display connection,
which drops a key without a word while the machine is stopped, so that one let go of then
stayed down in the guest. The monitor refuses it, and the release is sent once the machine
runs). The pointer does NOT go back on the display connection either (amended 2026-11-12 under the standing 2026-09-01
authorization; this paragraph first said `Mouse.SetAbsPosition`, and `RelMotion` when the
pointer is captured). QEMU gives a console one pointer mode: that of the pointer device
bound to the console, and with none bound that of the one whose driver came up last
(`ui/input.c`, `qemu_input_is_absolute`). `SetAbsPosition` is refused in the one mode and
`RelMotion` in the other. A guest of ours brings its mouse up after its tablet, so with the
devices as our launchers declared them every position the app sent was refused ("Mouse is
not absolute": seen with the app itself against a QEMU with no guest, 10.0.2 and 11.1.3).
Binding the tablet to the display makes the console absolute for good, which cures that
and rules `RelMotion` out for good. So the app keeps the monitor it attached through and
sends the pointer as QMP `input-send-event`, which takes a position and relative motion
alike: addressed to `gpu0` head 0; a press or a notch in one command with its place, which
the guest is handed as one report; the axis value the app's own, `ceil(x * 32767 / (W - 1))`,
the least value that the compositor's `ax * (W - 1) / 32767` brings back to x (QEMU's own
`x * 0x7fff / W`, which every frontend of its uses, comes back a pixel short). The launcher
binds the tablet to `gpu0` (`display=gpu0,head=0`, the tablet declared after the GPU,
because a bind to a display that does not exist yet fails without a word), so that an
event reaches one device whole; with the tablet bound to nothing QEMU hands the place to
the tablet and the button to the mouse. Relative motion is the captured pointer's, below.
UTM changes the mode with HMP `mouse_set` at each capture instead: a race against a guest
that brings a device up again, on an interface QEMU does not keep stable. What it costs:
QEMU's monitor
serves one client at a time, so the socket the app attached through is the app's while it
runs, and the monitor refuses input for a machine that is stopped. Resize: the app
calls `SetUIInfo(width_mm, height_mm, 0, 0, w_px, h_px)` on live-resize end (B4); the guest
must act on `VIRTIO_GPU_EVENT_DISPLAY` (B5 -- the Lictor change, coordinated with Astra).
HiDPI: the scanout is sized in backing pixels (`backingScaleFactor` x points) and the
millimetres encode the scale, so the guest renders at 200% into a 1:1 texture
(`tree:tools/run-vm.sh:366-376` already does this by hand with `THYLACINE_HIDPI`).
A picture of another size than the view is shown whole, centred, at one scale. A guest that
could not make a mode of the view's size made one of that size over a whole number k and
dropped the remainder (B5), so the view is k times its picture and under k pixels more: the
app draws that picture at k, each guest pixel on k by k of the view's, and the remainder is a
bar. The rule (decided 2026-11-12, under the standing 2026-09-01 authorization): the whole
scale below the filling one is kept when filling the view would make the picture at most one
of its own pixels larger; any other picture is filtered to fill. The rule goes by that
distance alone, so a mode pinned in the guest is drawn whole too where the view comes that
close to a multiple of it. A view of whole points at two pixels to a point is even both ways
and a halved mode divides it exactly, so there the rule changes nothing; what it changes is a
view with an odd side in pixels, a mode over three, and a picture the view has just moved a
little away from. A filled picture takes a rectangle of whole pixels too: the side that bounds
the scale has all of the view's, the other the nearest whole number. The pointer is mapped
through the same rectangle, found in the drawable's pixels, each way by the rectangle's extent
over the scanout's.
Cursor: Thylacine's pointer is NOT in the scanout. Lictor sends it down the virtio cursor
queue (`usr/lictor/src/backend/gpu/cursor.rs`, a 64x64 image), and under `-display dbus`
QEMU forwards it to the listener as `CursorDefine` (image and hot spot) and `MouseSet`
(position, and whether the guest shows one); whoever shows the screen has to draw it, as
QEMU's own cocoa window does. The app makes the Mac's pointer wear the guest's image while
it is over the picture (an `NSCursor`, sized so that an image pixel covers a guest pixel)
and shows none when the guest hides its own; the guest's position is not drawn from, because
the guest only repeats the absolute position it was sent, a round trip late. (The first
window, 4f02edd44, ignored both calls on a misreading of this paragraph's earlier text,
"Thylacine draws its own": it showed the Mac's arrow and no guest pointer.)

The captured pointer (decided 2026-11-12, under the standing 2026-09-01 authorization).
What it is for: the guest hands every motion to the surface that has the keys as deltas
(`TEV_PTR_REL`, `docs/TAPESTRY.md`, "PTR_REL is the mouse-look stream"), exact from its
mouse and made up from consecutive positions of its tablet, and the made-up ones stop
where the picture ends. Captured, the Mac's pointer is put over the middle of the picture,
held there (`CGAssociateMouseAndMouseCursorPosition(false)`, as `utm:Platform/macOS/Display/
VMMetalView.swift:343` and `qemu-11.1:ui/cocoa.m:1065` hold theirs) and hidden. Putting it
there first is this app's own: QEMU's window holds the pointer where it is
(`ui/cocoa.m:1056-1067`), and a pointer held over a menu or over another window would hand
the next click to that. A capture that cannot hold the pointer is not made. Each move goes
to the guest's mouse: `rel` events in a command addressed to no display. A button or a notch goes
the same way, in a command of its own. Measured with no guest on QEMU 10.0.2 and 11.1.3, the tablet bound and
not: such a command is one report on the mouse; a notch is the wheel's button going down
(its coming up is a stray key there too); QEMU passes any value on, and a zero as an event;
and with the tablet bound a position addressed to no display is refused. What is sent is
the event's own motion (`deltaX`, `deltaY`: points, with the Mac's acceleration in them)
times the guest pixels a point covers in the picture, the fraction kept for the next
event, so the guest's pointer goes as far on the glass as the Mac's would have. A button
comes up on the device it went down on, whichever way the pointer is sent by then:
capturing lets go of nothing. The guest's pointer is not the Mac's any longer, so the app
draws it: the image of `CursorDefine` with its hot spot on the place of `MouseSet` (Lictor
reports the hot spot's place; QEMU's cocoa window puts the image's corner there), in the
pass that draws the picture. On release the Mac's pointer is put where the guest's is
(`CGWarpMouseCursorPosition`) and let go. An event the Mac made before the pointer changed
hands, and the app takes after, is not read as one made after: a move is dropped, and a
press or a notch is sent with no place. The guest has one thing to change for this: it
makes a delta of the first position after the mouse's motion, from the last position
before it, which is the whole captured motion a second time; a position that follows
motion from the mouse is to seed and no more (`usr/tapestryd`, and the sentence of
`docs/TAPESTRY.md` that describes the made-up deltas).

Who captures: the person, with View > Capture Pointer, Control-Command-G (beside
Control-Command-F for full screen), and the same lets go. The app lets go by itself when
its window stops being key, when a menu opens and when it is left for another app; while
captured the window's title says how to let go. It also lets go when its window moves,
changes size, changes screen, or enters or leaves full screen (decided 2026-11-12 after
audit round 3, under the same authorization): the pointer is held at a point of the screen,
a window that has moved may no longer be under that point, and the next click would then be
another program's. QEMU's own window lets go on leaving full screen
(`qemu-11.1:ui/cocoa.m:1258-1262`). Weighed and not taken: holding the pointer again over
the picture's new place, which would keep a capture through a resize but has to follow a
window through an animation, and which no test here can try. Plan 9 has no capture, and
no relative pointer for a program at all: one that wants motion past the edge writes the pointer back
to the middle (`mouse(3)`: "Writing the mouse file, in the same format, causes the mouse
cursor to move to the position specified"; 9front's `games/doom/i_video.c` does so
whenever the pointer leaves the inner part of its window), and drawterm on a Mac obeys
with `CGWarpMouseCursorPosition` (`gui-cocoa/screen.m`, `mouseset`). There the program
decides, and that is what this is to grow into: a surface says it wants the pointer (a
word on its `ctl`, as `intent` is one; the SDL port's relative mode is told today and
tells nobody), the compositor passes that on, and the app captures while that surface has
the keys. It needs a way from the guest to the app, which is the interop service's (4.4),
and a word in Tapestry's protocol, which is its owners' to add. The person's chord stays
then as the way out. Rejected: capturing on a click in the window or on entering full
screen (QEMU's cocoa window when the guest's pointer is relative; two of UTM's settings,
`VMDisplayQemuMetalWindowController.swift:442-465`): a guest of ours takes positions, so
most of the time nothing wants deltas, and a capture only takes the Mac's pointer away. A
chord of modifiers alone (UTM's Control-Option, taken the moment both are down,
`VMMetalView.swift:188-201`: it fires inside any chord meant for the guest with those two
in it). Motion straight from the device (`GCMouse`): the guest adds no acceleration, so
its pointer would move a pixel a count; it is the right source for a surface that asks
for the pointer and for raw motion with it, and belongs to that trigger.

**With OpenGL in the guest: an IOSurface scanout** (as built 2026-12-23; `--boot --gl`, off
by default: `GPU-DESIGN.md` 9.2). For `virtio-gpu-gl` (virgl/Venus) the scanout is a GPU
texture and the DMABUF kinds do not exist on macOS (B2). The fork has
`org.qemu.Display1.Listener.Darwin.IOSurface`: the call `ScanoutIOSurface(id u, width u,
height u)`, and the signal `ReleaseIOSurface(id u)` by which the app gives a surface back.
QEMU copies each frame, on the GPU, into one of three IOSurfaces it draws into through
ANGLE's `EGL_ANGLE_iosurface_client_buffer`. A Metal shared event says that the copy is
done, and only then is the app told: nobody waits for the GPU, and the app never has a frame
that is not whole. The surfaces themselves cross once, when they are made, as XPC objects on
the helper's connection to the app (B7), each with its number and the first number that is
still in use; never as global surfaces, which any program on the Mac can open. The app has
an `MTLTexture` on each and copies nothing. A surface goes back when the last user of its
frame lets go, the GPU included, or at once if a later frame came before anyone drew it, so
a hidden window does not stop the guest. While all three are away the guest's drawing
waits, as it does for a dma-buf. Where a surface cannot cross (a client without that
interface, a QEMU somebody else started) the frame is read back into the memory of
Unix.Map.

This paragraph first had the guest's own scanout texture bound to the IOSurface, "zero
copies", after UTM's `spice-display-metal.m` (C2). UTM's recipe is a copy on the GPU, and
for a reason that holds here: whoever shares the guest's own texture shows it while the
guest draws its next frame there. At 2560x1600 on an M2 the copy is done 0.69 ms after it was asked for
(one in ten takes over 0.73), and asking takes 0.01 ms of the machine's thread.

Still to come: Venus scanouts, through `VK_EXT_external_memory_metal` or an `MTLTexture` on
the IOSurface; and the 2D path on an IOSurface too (QEMU writes the resource into its
memory), so that there is one way to the glass. Unix.Map stays for a QEMU without patches.

**Pacing.** `NSView.displayLink` (B6) at the display's rate (60 Hz on the M2 Air panel;
120 Hz on ProMotion externals): present only on damage, never block the D-Bus thread; the
guest's EDID claims the refresh rate the app passes (B4; the fork adds `refresh_rate` to
the D-Bus `SetUIInfo` or uses UTM's device property). Multiple displays: one QEMU console
per head is the D-Bus model (`ConsoleIDs`); v1 ships one head, and a window moving between
displays just re-paces (B6) and re-sends `SetUIInfo` if the scale changes.

### 4.3 3D route (ranked)

| rank | route | host pieces (all TRUSTED under I-45's host half) | guest needs | M2 Air (macOS 26.4) | every Mac |
|---|---|---|---|---|---|
| 1 | **virgl GL over ANGLE (GLES on Metal)** | upstream virglrenderer (C3) + libepoxy(EGL) + ANGLE from WebKit (C2) + our `egl_init` Darwin branch + IOSurface scanout | nothing new: tapestryd's virgl composition (C6) | works today in UTM; GLES 3.x under virgl | Apple silicon; Intel via ANGLE-Metal on Intel GPUs (UNVERIFIED here) |
| 2 | **Venus over a Vulkan-on-Metal ICD** | virglrenderer `-Dvenus=true` (C3) + render server (process mode) + MoltenVK (macOS 12+) or KosmicKrisp (macOS 26+, conformant 1.3/1.4, Google-backed) (C4) | the Venus guest client (designed, unbuilt; C6) | best ceiling; KosmicKrisp is the modern driver | MoltenVK on all; KosmicKrisp on 26+ |
| 3 | virgl GL over Apple CoreGL | UTM's "Apple Core OpenGL" backend (desktop GL 4.1) | same as 1 | deprecated API, Apple-silicon GL 4.1 | all Macs until Apple removes GL |
| 4 | gfxstream via rutabaga | rutabaga_gfx_ffi + gfxstream + ANGLE + a VoM ICD (C5) | a gfxstream guest ICD Thylacine does not have | UNVERIFIED on macOS QEMU | -- |

Recommendation: build 1 and 2 into the same QEMU (one `virtio-gpu-gl-pci` with
`venus=true` offers both capsets); ship 1 at beta, 2 when the guest Venus client lands;
keep 3 as a measured alternative if ANGLE's GLES profile loses something tapestryd's virgl
path needs; drop 4. Blob/hostmem on the M2 needs UTM's PCIe-window patch (D5). The CPU
composition path stays the universal fallback (`GPU-DESIGN.md` 4.5.9) -- the alpha ships
without 3D at all and must be fully usable.

Route 1 as built (2026-12-23): ANGLE is WebKit's copy at a pinned commit, built from its own
file lists for CMake, because no Xcode is needed for that; it gives OpenGL ES 3.0 and no
more. It is one library, `libangle.dylib`, which epoxy opens at the first call: a machine
without `--gl` never loads it. Without Xcode's Metal compiler ANGLE carries its own shaders
as source and compiles them when the display is first opened (3.8 s on an M2; macOS keeps the
result, and with it that takes 61 ms). WebKit's build leaves out two locks that ANGLE's own has, and without them contexts
that share are not safe on two threads; ours has both. Fences are waited for on a thread of
virglrenderer's, with an EGL sync and not a GL one, because ANGLE holds the lock of all the
sharing contexts for as long as a GL one is waited for.

### 4.4 Interop: `/mnt/mac`, drawterm turned around

The app serves the guest a 9P2000.L tree, and each session mounts it at `/mnt/mac`. The
operator decided this in votes M5 (2026-11-10) and M10 to M12 (2026-11-13). The kernel gains
no interface. There are three pieces.

- **The virtio-serial driver** (new, `usr/virtio-serial`).
  - It is a persistent, warden-bound userspace driver for the virtio console device (id 3,
    `VIRTIO_CONSOLE_F_MULTIPORT`). It opens the port named `org.thylacine.mac` and posts
    `/srv/mac` as a 9P service.
  - Each open of `/srv/mac` is a new connection (devsrv), and the driver gives it a channel on
    the port (the framing below).
  - So each connection is its own 9P2000.L session with the app. The kernel runs Tversion and
    Tattach over it, stamps the opener's principal as `n_uname`, and uses `/srv`'s message size
    (32 KiB, or 128 KiB for a bulk service), where a pipe pair would give 4 KiB.
  - The driver relays bytes and parses no 9P.
- **The session's mount** (vote M13, 2026-11-14). The kernel stamps a `/srv` attach with the
  principal of the Proc that opens it, and login runs as SYSTEM, so login does not open
  `/srv/mac` itself. It starts every session's program through **newns**, which it spawns as
  the user with the shell's capabilities.
  - newns opens `/srv/mac`, so the attach carries the user, and mounts it at `/mnt/mac`
    (MREPL) in its own namespace.
  - It then execs the session program (ut or halcyond) in place, as the same Proc, so the
    program and everything it starts have the mount from their first instruction. This is
    Plan 9's shape: login becomes the user, newns builds the namespace, then rc runs.
  - `mac` is one of login's RESIDENT names, so the boot registry's post reaches the session.
  - With no port (not on a Mac) there is no `/srv/mac`, so there is no mount, and nothing is
    said. With the port and no app on the line the open fails at once; newns says so in one
    line and starts the session program anyway.
  - newns mounts the session's `/dev/tapestry` the same way (vote M104,
    COMPOSITOR-SUPERVISION.md section 10 item 7).
- **The app's 9P server** runs one 9P2000.L session for each channel.

**The channel framing (ABI; version `mac1`).**

The framing is little-endian, as virtio and 9P are, and every frame is

```
size[4] type[1] chan[4] data[size-9]      size counts the whole frame
```

| type | name | direction | chan | data | meaning |
|---|---|---|---|---|---|
| 0 | HELLO | both | 0 | `version[s] maxframe[4]` | the first frame each side sends on a fresh line |
| 1 | OPEN | driver -> app | new id | none | a guest connection; the app starts a 9P2000.L session on it |
| 2 | DATA | both | open id | bytes | the next bytes of that channel's 9P stream (stream, not message, boundaries) |
| 3 | CLOSE | both | open id | none | the sender sends no more on the channel |
| 4 | RESET | driver -> app | 0 | none | the driver found the line malformed; the app ends its connection and connects again |

- `version[s]` is a 9P string (`len[2]` then UTF-8). This version is `mac1`, and a peer that
  answers another version ends the line.
- `maxframe` is the largest frame the sender accepts, at least 4096. No side sends a frame
  larger than its peer's `maxframe`.
- The driver chooses channel ids, never 0.
- An id is free again only once each side has sent CLOSE for it. A guest hang-up makes the
  driver send CLOSE, after what the guest wrote before it: the driver reads a connection that
  ended to its end, so a close's Tclunk, which the kernel sends without waiting for its reply,
  still goes as DATA first. While the line is full the driver reads no connection, and one
  that ended waits for the line to drain. A CLOSE from the app makes the driver hang up that
  connection, and the guest's mount reads EIO.
- A channel's end -- a CLOSE from the driver, the line's end, a stream that is not 9P, or the
  app having no room for what waits for the session (below) -- clunks every fid its session
  still holds, and each clunk does what it would have done, as Plan 9's lib9p destroys a
  connection's fids (vote M55). The app records the count last (`chan N hangup: K fid(s)`).
- One channel never stalls another. The driver keeps a bounded queue per channel toward its
  guest connection, and closes a channel whose queue passes its bound.

**A fresh line, and stale bytes.**

QEMU drops the guest's writes while no app is connected. It takes one socket client at a time
and accepts again after a disconnect, so a restarted app connects again. It tells the guest
which with `VIRTIO_CONSOLE_PORT_OPEN` 1 or 0 (`hw/char/virtio-serial-bus.c`). The following
rules keep one connection's bytes out of the next.

1. The driver puts only whole frames in each transmit buffer it hands the device. QEMU
   discards whole buffers at a disconnect, so a new connection begins at a frame. A device
   reset breaks this. The driver's own reset (2.4), after a new app has connected, drops the
   rest of a buffer QEMU was part way through writing to that app: QEMU writes to the new app
   the frames the guest offered after QEMU's close and before the guest read it, and the reset
   detaches the buffer it holds whether or not an app is connected. Rule 4 ends such a line.
   The kernel also resets the device when the driver dies, and so does a machine reset; each
   can cut the buffer QEMU is writing to an app past its HELLO, and the next driver's HELLO then
   joins the half frame. Nothing mends that line yet: it is owed with the guest's reboot (vote
   M64). Today neither reaches it, since the warden does not restart a driver after READY and
   the guest cannot reboot.
2. At PORT_OPEN 0 (the app went away), the driver:
   1. closes every channel (each guest connection hangs up and its mount reads EIO);
   2. discards every byte the receive queue has already delivered. QEMU handles a
      connection's reads and its close in order on its one main loop, so its bytes are
      pushed before the control event; the driver reads the data queue's used index after
      it reads the event;
   3. drops its parser's state;
   4. if a transmit buffer is still out once the used ring is read, resets the device and
      starts it again (vote M56). QEMU keeps the buffer a full line held at the disconnect:
      `virtio_serial_close` detaches it and never hands it back, so without the reset each
      such disconnect would cost the line one of its 16 buffers for good. A reset is virtio's
      one way to take a buffer back; the console's handshake then runs again, and QEMU says
      PORT_OPEN 1 if an app is already back. A disconnect with every buffer back resets
      nothing.
   QEMU answers each port's PORT_READY with its PORT_NAME and, while an app is connected, a
   PORT_OPEN 1. For an app it had already said was there before the name, that open is the
   same connection, not a new one whose close was lost.
3. At PORT_OPEN 1, the driver sends HELLO before anything else.
4. The app, on connecting, discards whole frames until the driver's HELLO arrives. It then
   sends its own HELLO, and sends nothing before that. Before the driver's HELLO, bytes
   followed by 5 s with none is a cut line (rule 1's first case): the app closes its connection
   and connects again. The bytes may end in an unfinished frame, or the HELLO may have
   completed the cut frame as its last 19 bytes and been discarded with it. With nothing yet
   received the app waits on, since the VM may not be up. After the HELLO there is no such
   wait: the driver resets only at the app's own departure, a paused VM can hold a frame half
   written, and rule 1's other resets leave a line that no wait tells from a paused one.
5. A malformed frame (unknown type, size below 9 or above `maxframe`, DATA or CLOSE on a
   channel that is not open, OPEN on one that is) ends the line.
   - If the app finds it, the app closes its connection and connects again.
   - If the driver finds it, the driver sends RESET and discards input until the next
     PORT_OPEN 0.

**The tree, version 1 (ABI).**

The attach takes the empty `aname`, and any other answers ENOENT; other anames are reserved
for later trees. A file added later is not a format break; a name or format changed is.

```
/mnt/mac/
  keymap             what the keys type in the Mac's keyboard layout
  snarf              the Mac pasteboard's text
  folders/<name>/    each folder the person shares in the app
```

- **`snarf`** is drawterm's `/dev/snarf`, served by the Mac.
  - A read at offset 0 takes the pasteboard's current plain text as UTF-8, and reads at later
    offsets continue that snapshot. A pasteboard with no text reads as empty.
  - macOS (15.4 and later) may ask the person before it gives an app a text, and a Mac program may
    be slow to bring one that it promised. The read waits for that, and the session answers
    everything else meanwhile. A question is for all who asked before it was put, and one that no read
    waits for any more is given up. One question stands for a fid, and the reads of that fid that come
    before its answer get their parts of the one text. A text that is there and is not given never reads
    as empty: EACCES where macOS asks or denies, else EIO. EIO also when others changed the pasteboard at
    each look of two seconds. What a person refused is not put to them again until something is copied.
  - Two processes of the app's own use the pasteboard, one for reads and one for sets. AppKit's
    pasteboard has no lock, AppKit uses it by itself on the app's main thread, and some content ends the
    process that reads it. There that is not the app with the running machine.
  - A fid opened for writing (with or without O_TRUNC) collects what is written. Its clunk sets
    the pasteboard to those bytes, replacing what it held; with nothing written, that is empty.
    Invalid UTF-8 becomes U+FFFD. The channel's end clunks such a fid too, so a write the guest
    never clunked sets the pasteboard, and so does a Tversion, which clunks every fid as
    version(5) says (vote M59). The clunk's reply comes when the text is set, and no question delays
    it. The reads after it get what was set, but for a fid that has asked already. When the app cannot set
    a text, the open for writing is EIO, and a clunk whose text was not set too. The guest's kernel does
    not wait for a clunk's reply, so a program hears of it at the open.
  - Opening O_RDWR answers EACCES.
  - Past 16 MiB, a write answers EFBIG, and so does a read of a larger pasteboard text.
  - A write that is refused, for its length or for want of memory (ENOMEM), ends its text: every later write
    of that fid gets the same answer, and its clunk sets nothing, also the one at a Tversion or at the
    channel's end. A part of a text never replaces what the pasteboard has.
  - Its stat shows size 0 and mode 0600.
  - Its qid version is the pasteboard's change count (an addition, vote M159, 2026-12-29), the low 32 bits
    of it, in a walk, an open and a stat alike. Every copy raises it, and a set through this file by one.
    So a program sees that there is another text without reading it, which macOS may ask the person about.
    The version is asked for BEFORE the text, and that one is kept with it: a read that is asked for after a
    count was told gets no older text than the one that was counted. The exception is a fid whose question
    stands already: its next read gets the answer to that one. A listing says 0, as of the files of a folder.
  - The version 0 is equal to no other, and says nothing about the text. Whoever gets it reads again when the
    text is wanted, not at each look. It stands for a count that is not known: an app from before this, no
    process to ask, or one that did not answer within a second. It also stands for a count whose text was
    read and did not come: the read gave no bytes, EACCES or EIO. A text may come by that same count, for a
    copy clears the pasteboard, which is counted, and brings its text after that, which is not; and a person
    may allow the app later on. Such a count is not told again when somebody has read the text that came, for
    another may have kept it with none. The next copy ends that. A read that is refused for another reason
    (ENOMEM: no room for the text at the moment, or too many reads wait) says nothing about the text, and its
    version stays what it was: it is not kept with no text, and the next look reads again.
  - It cannot be created, removed or renamed.
  - When to read it and when to write it is the guest's clipboard broker's business (corona's
    policy). The file is an offer, never a second clipboard.
- **`keymap`** (an addition, vote M154, 2026-12-29) is the layout in force on the Mac, as a text in the form
  of `docs/TAPESTRY.md` 18.4. The guest gets the places of the keys, which are the same whatever is printed
  on them; this says what each of them types alone, with Shift, with Option and with both, and what an accent
  makes of the letter after it. The compositor and Lictor read it, each for itself.
  - It is what macOS itself says of its layout (`UCKeyTranslate`), for the kind of keyboard that was typed
    on last. `name` is the first language that the layout is for, two or three letters in capitals and `MAC`
    where it names none, and `title` its name in macOS's menu.
  - A key that gives more than one character has `none`. An accent is called by what it gives with the space
    bar. A letter that waits for its tone, as Vietnamese vowels do, is typed without one. Past 1,024 pairs the rest is left out, those of the letters typed with Option first.
  - A read at offset 0 takes the text in force, and reads at later offsets continue it. The next read at
    offset 0 of the same open file waits until the text is another than the one that it had, so whoever
    follows the layout asks once for each change. (A second read of rio's `wctl` waits in the same way.)
    There and back again before anybody read is no change. The file never reads as empty: until the app
    knows the layout, the first read waits too.
  - A read that waits ends with EBADF when its file is closed. After a flushed one the file is as it was,
    and the next read waits for the same change. A session has at most 16 questions about the layout, and
    past them a read is ENOMEM.
  - Any open but for reading answers EACCES. Its stat shows size 0 and mode 0400. It cannot be created,
    removed or renamed.
  - The guest asks for it where its command line has `thylacine.keymap=mac`, which the app and
    `tools/run-vm.sh` write for a machine with this line.
  - The app looks at the layout as it starts, when macOS says that the person went to another one, when its
    window gets the keys, and at the first key from another kind of keyboard.
  - It says which layout the person uses. It says nothing of what they type.
- **`folders/`** lists one directory per folder the app shares, named as the app names it
  (non-empty, no `/` or NUL, not `.` or `..`): the folder's own name, with a number behind it
  when another has that name (`work-2`). The list is empty when nothing is shared.
  - Each directory is that host folder's tree, read-only or read-write as the app's setting
    says. A modifying operation on a read-only folder answers EROFS.
  - The guest's kernel checks the modes the app reports before it asks the app (dev9p enforces
    rwx, `kernel/dev9p.c` `.perm_enforced`, IDENTITY-DESIGN 9.7), and a read-only folder's
    modes carry no write. So an ordinary user's create, open for writing (a truncation among
    them), rename or remove there is refused in the guest with EACCES, and the app never sees
    it. EROFS answers what the kernel passes on: the owner's change of a mode or of explicit
    times, and any change by a process whose CAP_HOSTOWNER overrides the mode (vote M14).
  - The list changes while the guest runs, as the person changes it in the app's Folders menu,
    and no mount is made again for it. `folders/` lists what is shared at that moment, and its
    modification time is that of the last change. Once a folder is not shared any more, every
    request on it or on anything in it answers ESTALE, on a file that was open too; only a clunk
    is answered as ever. What the guest has read by then it has.
  - A folder that is shared again, or made read-only or writable, is another folder to whoever
    held something of the first one: what was held stays ESTALE, and a new walk finds the new one.
    So no request is answered by a rule other than the one its file was opened under.
  - **A share is the folder the person chose, and not whatever comes to be at its path.** The path is
    resolved once, when they choose it: the one path to that folder with no link in it, and its
    volume's UUID. From then on it is opened with no link followed, and is the share only on that
    volume. A guest that may write to a folder above it could otherwise put a link in its place, and
    a stick of the same name would be taken for the one that was shared. Each walk from `folders/`
    into the share looks at the path anew, so a folder that was replaced, or a volume that was taken
    out and put back, is found again; one that is not there answers ENOENT.
  - **No share reaches the app's own directory** (4.7: the guest's disks and this list are in it).
    A share of it is refused, and one of a folder above it finds EACCES there. Nor is anything moved,
    removed or replaced that leads to it (EACCES): each directory above it, and each link that the path
    the app was given goes through. Another directory could otherwise be put where the app looks for its
    own at the next start.
  - What the guest can have the app hold is bounded: open files (4096, or half of what the app may
    open, if that is less: ENFILE past it), record locks (8192: ENOLCK) and 256 MiB of everything else:
    fids and the paths they name, texts and listings that are open (ENOMEM), and buffers for messages
    above 8 KiB (past it 8 KiB is the msize agreed). One session has at most half of each. Requests that
    wait for their session have a bound apart from these, since a channel that is past it is closed: each
    channel has 1 MiB that no other can take, and past that up to 16 MiB out of the 64 MiB that all have
    together. There are at most 256 sessions, and a channel more is closed as it opens; the line goes on.
    Only a guest that leaves another 256 channels unclosed loses its line. Replies are sent as they are
    made, not when all that was asked for at once is answered. A share that is stopped has its descriptors
    closed and its locks dropped at once, whether the guest clunks or not.
  - An open fid goes nowhere (EBADF), but a walk of no names makes another fid of its file, as Stratum
    allows: the guest's kernel takes a process's own locks through one (ARCHITECTURE 9.6.11). That fid
    is about the file that was open, whatever has its name by then.
  - The app never follows a host symbolic link while it resolves a walk or an open. A link is
    served as a link (readlink), and every open stays beneath the folder's root (macOS
    `O_NOFOLLOW_ANY` on each step).
  - The guest's driver posts `/srv/mac` declared remote (HAUL-DESIGN 4.8: the line's transport
    leaves the guest), so a link a folder holds is a served link. The guest's kernel resolves it
    beneath the session's mount, never from the guest's root (DISTRO 4.6).
  - The app does the I/O as the Mac user. A host file that user cannot reach answers EACCES.
- **Errors** are the Linux errno values 9P2000.L carries in Rlerror. The app translates macOS's
  numbering, which differs (ENOTEMPTY is 66 on macOS and 39 on Linux).

**Ownership.**

Every file and directory is reported as owned by the attaching user: uid and gid are the
attach's `n_uname`, which is the principal the kernel's permission check compares
(`kernel/include/thylacine/perm.h`).

- The owner bits are the host file's owner bits, with write taken away on a read-only folder.
- Group and other have none.
- A setattr that changes ownership answers EPERM.

This is WSL's drvfs rule, and it avoids UTM's virtfs problem, where files keep the macOS uid
and only root can reach them. A session's mount is in its own namespace, so no other user
reaches it.

**Policy** lives in the app: which folders are shared, read-only or read-write (its Folders menu,
kept beside the person's system, 4.7; or `--share`, for one run), and whether the clipboard goes
both ways. This is the way a drawterm server decides what it exports.
Shared folders are served by the app's own 9P server, not by QEMU's `-virtfs local`: one
transport and one policy point (vote M5).

**When the app goes away.** Every channel closes, and every mount of the line reads EIO, as a
Plan 9 mount does when its server hangs up. When there is an app again, the next walk into such a
mount has the kernel open `/srv/mac` again by its name, for the user whose mount it is
(NET-SUPERVISION-DESIGN.md, vote 226). So a session has its folders and its clipboard back without a login. What
was open stays EIO: a program opens it again. The app's lifetime is the VM's, except after an app crash that leaves the helper
running, and after a Close: the machine that was put away goes on with another app (4.8). It
believes that it is connected still, and a request into a session that this app never had is
answered by nobody. So the app connects to the line of such a machine only when its memory is
in. QEMU then tells the guest of the change, and the driver's HELLO opens the line anew.

**Quit (vote M12).**

The app asks QEMU to press the `virt` machine's power button (QMP `system_powerdown`). The
press reaches the device tree's `gpio-keys` node, `KEY_POWER` on the PL061
(`hw/arm/virt.c:1606-1621`).

- A new guest power-key driver, warden-bound to the PL061, turns the press into an orderly
  shutdown. Power control therefore rides no interop file and needs no interop line.
- The shutdown is Plan 9's (vote M16). The driver carries it through itself (vote M131): it
  ends every login session (vote M125), syncs and halts stratumd, then writes `off` to a kernel control file,
  `/ctl/power`. `off` powers the machine off (PSCI `SYSTEM_OFF`) and `reboot` restarts it
  (PSCI `SYSTEM_RESET`). The file opens for writing to the host owner, as Plan 9's
  `/dev/reboot` does, and to a holder of `CAP_POWER`, a right of its own for the driver (vote
  M124). A person at a shell gets it with `imperium power` and runs `fshalt` (vote M132).
  `docs/POWER-DESIGN.md` has all of it.
  A program's unsaved work is lost, as at a logout. The app's Quit says nothing of it.
- If the guest has not powered off within a bound the app chooses, the app asks the person
  before it stops QEMU.

The app's side:

- `applicationShouldTerminate` presses the button and answers `terminateLater`; the end of the
  machine, by QEMU's word `guest-shutdown` or any other, gives the answer. The window's title
  says "shutting down".
- The bound is 20 seconds. Then a sheet asks: Keep Waiting, which waits as long again, or Power Off. A
  second Quit brings the question at once. A run that has nobody to ask cuts the power.
- A guest that cannot save says why on its console, and what the next press of its button does: it tries
  again, and if that fails too it switches off without the save (POWER-DESIGN 5). That is a person's to
  decide, so waiting presses nothing. The app looks at the guest's console once a second from the press on.
  When the guest has said what the button does, the sheet comes at once, has the guest's reason and that
  line, and offers Press Power Button or Power Off.
- While `terminateLater` stands, AppKit takes a second `terminate:` for the answer yes, and asks
  nobody (seen on macOS 27.2). So the application object holds that one back. A second quit event,
  the Dock's or a logout's, is dropped by AppKit itself.
- The wait is a run loop inside the call to `terminate:`. The main queue is served in it only if
  the call did not come from the main queue, so a signal's Quit goes through the run loop.
- A press before the guest is up is kept by the machine and carried out when the start is over
  (`docs/POWER-DESIGN.md` 7), so a Quit during a start may bring the question.

**Not in version 1:** `display/` (virtio-gpu already carries the size and the scale), `power`,
`time` and `open`. Each would be an addition. The guest needs no `time`: its kernel puts its
clock right by itself (4.8). The Dock's `open` comes with its station.

Transport detail: QEMU's side is `-device virtio-serial-pci -device
virtserialport,chardev=mac,name=org.thylacine.mac -chardev socket,id=mac,...`. The app's side
is the socket or an inherited fd. 9P over a byte stream is exactly what Plan 9 does over `cpu`
and `drawterm` lines.

### 4.5 App structure (Rust)

Crates: `objc2-app-kit` (NSApplication, NSWindow, NSMenu, NSEvent monitors, fullscreen via
`toggleFullScreen`, `presentationOptions`), `objc2-quartz-core` (`CAMetalLayer`),
`objc2-metal` (device, command queue, blit), `objc2-io-surface`, `objc2-foundation`
(`NSXPCConnection` or raw libxpc via `extern "C"`), `zbus` 6 p2p (+ the `qemu-display`
crate as the typed proxies; MIT), a 9P server crate (there is none in the tree's userspace
that targets std; write a small one -- the message set is 13 verbs).
No winit, no wgpu: the window needs native menus, kiosk presentation options, IME and
exact key routing (R2), and the drawing is one textured quad (F11). Threads: main (AppKit
+ display link), D-Bus (one thread that owns both connections and never leaves `block_on`:
zbus 6 has no executor thread of its own and QEMU calls the listener synchronously, M-3),
input (so that the window's thread never waits for QEMU), 9P server, XPC. The list of shared
folders is one object that the main thread changes and every 9P session asks
(`app/src/interop/shares.rs`), and neither waits for the other's host calls. Rendering with
raw Metal keeps the IOSurface path a two-liner (`newTextureWithDescriptor:iosurface:plane:`).

### 4.6 The QEMU fork

Base **v11.1.4** (vote M8: 11.1.x stable; the step from 11.1.3, which the findings were
read in, touches none of `ui/`, `target/arm/hvf`, virtio-gpu or the `virt` machine):
in-kernel GICv3 + vGIC save/restore + nested + SME are upstream (D1-D3), so the queue
starts small. Patch queue (git branch `thylacine/11.1`, one patch per file-topic,
`git format-patch` into `macrunner/qemu-patches/`, rebased per stable point release).

As built (2026-12-29), 31 patches:

- `0001` `ui/dbus.c`: `-display dbus,p2p=on,fd=N`, item 6 below.
- `0002` `system/main-xpc.c`, the program `qemu-xpc-aarch64`: QEMU as an XPC service (4.1).
- `0003` `util/osdep.c`: a guest's flush reaches the medium. QEMU answered it with `fsync`,
  which on macOS hands the data to the drive and promises nothing of the order it is
  written in; Stratum's commits need that order. It is `F_FULLFSYNC` now, as in Apple's own
  virtual machines.
- `0004` `target/arm/hvf/hvf.c`: item 8 below, and what belongs to it: an instruction that
  cannot be fetched (a jump to a device, or to nothing) is an abort in the guest, where QEMU
  tried it again without end and wrote a line to its log each time (490,000 in ten
  seconds); a bad page table met by a cache operation or an address translation is one too,
  where QEMU skipped the instruction as if it had worked; an exit of no known kind is an
  undefined instruction. A system error (SError) is no instruction's doing and changes nothing
  in the guest. `macrunner/helper/test/abort.sh` is its test.
- `0005` `net/slirp.c`: `-netdev user,host-loopback=off` (4.8). `macrunner/helper/test/net.py` is its
  test.
- `0006` `target/arm/hvf/hvf.c`: a request to leave the guest is not lost. Hypervisor.framework forgets
  one that comes while the vCPU leaves the guest for another reason, and the loop went in again without
  a look. The monitor then waited for that vCPU for ever: with a guest that uses a device all the time,
  after 2 and after 12 questions. `macrunner/helper/test/leave.py` is its test.
- `0007` `target/arm/hvf/hvf.c`, `accel/hvf/hvf-all.c`: a vCPU that macOS holds goes on (below).
- `0008` `ui/egl-helpers.c`: a rectangle that is read back goes to the rows it comes from.
  Upstream puts every one at the top of the picture.
- `0009` `ui/egl-helpers.c`: OpenGL ES by ANGLE, item 1.
- `0010` `ui/dbus-listener.c`, `ui/iosurface-frames.m`, `system/main-xpc.c`: item 2 (4.2).
- `0011` `hw/display/virtio-gpu-virgl.c`: what a guest has written to the log is bounded, ten lines in
  ten seconds. A program that draws wrongly had one for each draw, and pushed QEMU's own words out.
  The few lines that virglrenderer has about the host itself (fences, the switching of contexts) are
  counted apart, and a reset tells what was left out.
- `0012` to `0021` `hw/audio/virtio-snd.c`: the sound device can be saved (E4). This is Alexander
  Mikhalitsyn's series of 2026-07-13, its fourth version, on Volker Ruemelin's; upstream had not merged
  it. It gives a stream its states and takes the device's mutexes away. `0014`, `0018` and `0021` are
  ported by hand, for 11.1.4 checks a message's size in a place of its own.
- `0022` to `0026`, the same file, ours, for what a guest could do. The mutexes had made a hang of a
  message whose answer points at the device's own registers. Without them it was a use after free, so
  that answered messages now go into the ring from a guarded bottom half, when nothing else of the
  device is at work (`0022`). The voice stays open over a release, or the end of each sound is cut off
  (`0023`). A command at the wrong time is refused, and the device goes on (`0024`). A message has at
  most 1 MiB and memory of its own only while it is played, what is left of one below a whole frame is
  nothing to wait for, and the reset of one queue lets its messages go (`0025`). The messages themselves
  are saved, with how far each was played; the series saved how many they were. A state that is cut off,
  or that names memory which is not there, is refused, where QEMU ended by an assert (`0026`).
  `macrunner/helper/test/sound.py` is the test of all of them: it plays the guest, over qtest.
- `0027` `audio/coreaudio.m`: what macOS calls when the Mac's sound goes to another device had a pointer
  to a voice that may have been closed meanwhile.
- `0028` `audio/audio-mixeng-be.c` and `audio/coreaudio.m`: a voice that has stopped is disabled when the
  Mac has played what it was given. QEMU disabled it when its own mixer was empty, with up to 46 ms still
  in the ring for Core Audio, and those were heard at the beginning of the next sound.
- `0029` `audio/audio_template.h`: that a voice cannot be opened is said once. A guest can ask for one as
  often as it likes.
- `0030` `hw/virtio/virtio-bus.c`: a stop of a device's ioeventfds does nothing within another stop of
  them. The first hands on what is pending, and a guest whose ring lies on the device's own registers
  could end QEMU by an assert there, also while its machine was being saved.
- `0031` `hw/input/virtio-input.c` and `virtio-input-hid.c`: a saved machine has its keyboard's lamps. The
  app keeps the guest's Caps Lock as the Mac's by them, and after a load they were all out. A keyboard
  that is reset has them out, where the last driver's stayed. They are saved in the class's own
  description, for a subsection of the device's would end the load: `virtio_load` takes any name that
  begins with `virtio` for one of its own.
- `0032` `hw/input/virtio-input-hid.c`: a guest that told the mouse or the tablet the state of a lamp ended
  QEMU by an assert.

virglrenderer (upstream's main at a pinned commit: 1.3.0 lacks bounds checks made since) has
twenty, `macrunner/virgl-patches`: six of UTM's, by their authors, for a host with OpenGL ES
3.0, two of ours for the thread that waits for fences, and twelve of ours for what a guest could do:

- `0009`: that thread told a fence through a context that had been freed meanwhile, a function
  pointer out of memory the guest can fill.
- `0010`: a reset of the device while that thread waited for a poll stopped QEMU for good.
- `0011`: a fence for which no sync object can be made is told when its work is done. It was dropped,
  and with it every one after it.
- `0012`: a copy between textures that cannot be drawn into gave the guest the helper's old memory,
  where the source's backing was short.
- `0013`: a surface of more than one layer ended the helper: OpenGL ES 3.0 lacks the function for it.
- `0014`: any other function it lacks is an error of the context that led to it, by epoxy's own hook.
- `0015`: the result of a query that was never ended was eight bytes of the helper's stack.
- `0016`: that copy did nothing for a plain texture and for an array's last layers, and what it did copy
  was right for whole levels alone. Its buffer has the size of what is copied.
- `0017`: that copy reads the guest's memory of the texture. An upload that came from elsewhere, as Mesa
  sends one to a texture in use, was not in that memory, and the copy looked for the level in the wrong
  place from then on.
- `0018`: a timestamp query was never answered, and the program that asked waited for good. ANGLE has timer
  queries on Metal and no timestamps, so the answer is the Mac's clock when the query ends. That is
  earlier than the GPU's own time by the work it has still to do; the time that something takes
  (`GL_TIME_ELAPSED`) is the GPU's. Two such answers compare with each other. With
  `glGetInteger64v(GL_TIMESTAMP)`, which Mesa answers from the guest's clock, they do not: the Mac's
  began with the Mac. On any other host of virgl the GPU has a clock of its own too.
- `0019`: two lines of the log began with the name that a program gives its context, so it could write
  one that begins like the host's own (QEMU's `0011` sorts them by that). The name comes last.
- `0020`: a program that asked how many primitives it draws (`GL_PRIMITIVES_GENERATED`) lost its context.
  OpenGL ES has that query with geometry shaders only, and ANGLE on Metal has none. Without them the number
  follows from the draws, so the library counts them while the query is active: vertices, instances, and
  the indices where one of them can restart.

ANGLE has three, `macrunner/angle-patches`. `0001`: a command buffer that Metal ended with an error counts as
over, and its error is told to no other context. `0002`: a context that waits for another's fence gives
the GPU no event to wait for. All contexts have one queue, whose order is that wait already (Metal tells
the ends of its command buffers in the order of their commits, which `helper/test/angle.m` asks); and an event
that a failed buffer was to signal never comes, so that everybody's work stood behind the wait. `0003`: a buffer that was
mapped for reading keeps what ANGLE made of its contents, indices of a byte as shorts and the like. The next draw
made that anew for the whole buffer, and `0020` above maps the indices before each draw. `0001` goes with a build switch of ANGLE's that has to be given its two words as well
(`angle/CMakeLists.txt`). By ANGLE's default one such buffer, which any
program of the Mac that hangs the GPU can cause, ends every fence and every new context for good.
epoxy has one, to find ANGLE. `macrunner/helper/test/angle.sh` tries all of it without a machine, with
the guest's own commands.

**A vCPU that macOS holds.** When the Mac is short of memory, macOS makes pages of a guest read-only
for a moment to learn which are in use. The guest's next store there is a permission fault of the
second stage, for which the CPU does not give the guest-physical address, so macOS walks the guest's
own page tables. If its sweep has set aside a page of those tables too, the walk fails, and the
framework enters the guest again at the same store, without end and without a word to QEMU. A vCPU
stood like that for up to 5.5 seconds (macOS 27.2.1, M2, 8 GB); a kernel test that waits for
the other CPUs fails then. Read from the exit block the kernel shares with the framework: reason 11,
a write, a permission fault of level 3, and a physical address of all ones.

What ends it is a new entry for the tables' pages. A pause, an access by the host, the same rights
given again for the one page, and another page unmapped and mapped did nothing. A second stage of
4 KiB pages (macOS 26) has it as well. So the repair is a watch: a timer looks at the vCPUs ten times
a second, and one that stays in the guest and uses the processor is made to leave it. If its registers
are those of the last look and less than three quarters of the thread's processor time was the
guest's, it is held, and QEMU takes the right to write from all of the guest's memory and gives it
back (`hvf_renew_memory`, under a millisecond for 2 GiB, and then the guest enters its pages again).
The share is what tells it from a guest that spins at one instruction: 42 percent against 99.
Five boots each on a Mac short of memory: without the patch macOS held the vCPUs for 28.8 seconds in
all and for 3.5 in one go, with it for 4.8 and 0.4, and each of the 19 it found went on at the first try.
That taking the right to write and giving it back harms no guest is `macrunner/helper/test/renew.py`'s to
show: the kernel's own suite passes while it is done a hundred times a second.

Item 5 is not needed (H3), and item 3 became the copy of 4.2. The rest of the list is still
to come, each with the work it serves:

1. `ui/egl-helpers.c`: a Darwin branch of `egl_init()` using ANGLE's
   `eglGetPlatformDisplayEXT(EGL_PLATFORM_ANGLE_ANGLE, ..., EGL_PLATFORM_ANGLE_TYPE_METAL)`
   -- upstreamable (mirrors the existing WIN32/ANGLE branch, C1).
2. `ui/dbus-listener.c` + `dbus-display1.xml`: `Listener.Darwin.IOSurface` -- upstreamable
   (mirrors `Win32.D3d11`).
3. `hw/display/virtio-gpu-virgl.c`: IOSurface-backed scanout textures (ANGLE iosurface
   client buffers) -- upstreamable with 1-2.
4. `hw/arm/virt.c`: UTM's "shrink the high PCIe MMIO window to fit small PA spaces"
   (D5) -- upstreamable; check whether UTM has sent it.
5. `target/arm/hvf/hvf.c`: UTM's WFI lost-kick fix (H3) -- upstream candidate; verify
   against 11.1's current kick path first.
6. `ui/dbus.c`: accept the p2p client fd from the command line / inherited fd (4.1) --
   upstreamable as `-display dbus,p2p=on,fd=N`.
7. `SetUIInfo` refresh rate (B4) -- upstreamable as a new interface version.
8. `target/arm/hvf/hvf.c`: an undecodable data abort (ISV=0, or a stage-1 walk fault) is
   reported and injected into the guest as an external abort instead of `assert` (H4) --
   upstream candidate (it is their TODO).
9. Build: single target `aarch64-softmmu`, arm64 host only (vote M3), every option off but
   the ones used: hvf, the D-Bus display, pixman, coreaudio, slirp, fdt, opengl and
   virglrenderer. No virtfs, which vote M5 left without a use. No TCG: the app runs
   its guest on the hypervisor or not at all, and a program with no code generator needs no
   leave to make memory executable. The devices are the ones on the app's command line
   (`macrunner/helper/thylacine.mak`).

**The libraries are built with it** (`macrunner/helper/build.sh`): glib and ANGLE as dylibs,
pixman, libslirp, libfdt, epoxy and virglrenderer into the program, all for macOS 15.0 and
from pinned tarballs, or for ANGLE and virglrenderer from a pinned commit whose files are
checked against their git tree. A library
from Homebrew is built for the macOS it was installed on: on a Mac with macOS 27 its glib and
libslirp start on nothing older, against vote M3. `macrunner/check-macho.py` refuses a
bundle with such a file, with a library that is neither the system's nor its own, or with a
path of the building Mac in it.

Dependencies and bundling: glib/gio/gobject/gmodule, pixman, libslirp, zstd (optional),
libfdt, libepoxy (EGL only), ANGLE (`libangle.dylib`, EGL and OpenGL ES in one), virglrenderer (+
`virgl_render_server`), MoltenVK (`libMoltenVK.dylib`) and/or KosmicKrisp
(`libvulkan_kosmickrisp.dylib` + ICD JSON) with the Vulkan loader. All relinked to
`@rpath` / `@executable_path/../Frameworks` with `install_name_tool` (or built with
`-Wl,-rpath`), every dylib ad-hoc signed. Licences: QEMU GPLv2 (source offer), ANGLE BSD,
virglrenderer MIT (C3), libepoxy MIT, MoltenVK Apache-2.0, KosmicKrisp/Mesa MIT, glib
LGPL-2.1+, pixman MIT, libslirp BSD-3, libfdt BSD/GPL dual -- all compatible with
redistribution alongside a GPLv3 app; glib's LGPL needs the dylib (not static) form.
Size: section 3.6 P4.

### 4.7 Packaging, signing, first run, updates

- Bundle (`macrunner/bundle.sh`): `Thylacine.app/Contents/{MacOS/Thylacine,
  XPCServices/thylacine-vmm.xpc, Helpers/stratum-mkfs, Resources/guest/{manifest, data}}`. The guest
  (`bundle.sh --guest`) is what `tools/build.sh` built, packed by `macrunner/pack-guest.py`: the
  number of the app's build, the names and sizes of the kernel, the ramfs and the system's disk, and those
  runs of their bytes that are not zero: a bundle's signature is made and checked over every byte a file appears
  to have, and a disk is mostly hole. There is no pool in it and no key of one. `stratum-mkfs` makes a person's
  (`macrunner/disk-maker.sh`), from the commit of Stratum that the guest names. The helper's dylibs are in the helper's own `Contents/Frameworks`, with the licences
  and what it was built from in its `Resources`: it is a GPLv2 program whole by itself, and
  the app loads none of its libraries.
- A person's system is `~/Library/Application Support/Thylacine/system`: a disk of 64 GB, its key and a page that
  names the version that it starts with, which is in `versions` beside it (`docs/SYSTEM-DISK-DESIGN.md` 7.1). The app
  without arguments runs it, and makes it at the first run (`app/src/systems.rs`, `app/src/install.rs`): under another
  name, synced, renamed, so that it is there whole or not at all. One app at a time has it (a lock on the directory).
  Beside `system`, the file `folders` has what the person shares with the guest: a line for each, the
  UUID of the folder's volume (`-` if it has none), and the folder as `--share` takes it. A change
  that takes something away is on the disk before the menu says that it is done; if it cannot be
  written the old list is removed, so that the next start does not share what was taken back. A new list
  that has the old one's place stays, also when the disk will not say that it is written: the person is
  told that a loss of power may undo the change. A line
  that this run could not take goes back as it was, and the window says at the start which lines those
  are.
  The unpacking takes the place of the `clonefile` of a sparse template that E5 proposed, for
  the reason above.
- **What belongs together.** A ramfs opens one pool, by the key that is in it, so the app writes a person's key
  into a copy of the version's ramfs. The key and the version of the system's disk are in it from the bake, since its
  `/lib` belongs to its `/bin`: a version is those three files, or it is not there.
- **The system's files are on a disk that the machine only reads** (vote M143, `docs/SYSTEM-DISK-DESIGN.md`):
  `/goroot`, `/manual`, `/lib` and the rest of what a build brings. The app gives the three disks slots by name
  and says two of them to the guest. That disk, the kernel and the ramfs are what an update changes.
- **A newer version goes into the system that is there** (votes M143, M149, M150; section 7.3 of that design), at the
  next start from the beginning, with a copy of the system from before that takes no room of its own until one of the two
  is written to. The menu System goes back to it, updates after all, and removes it. When the new version has started and
  its guest never asked for a name, the next start asks whether to go back.
- **Other systems beside it** (vote M142). "Start With an Empty System" makes one as at the first run, once the guest
  has shut down as at a Quit, and starts the machine from it: it asks for its owner. The other one stays whole as
  `system.<n>`, and the menu has "Change to the System of <date>" for each that is kept, and a line that removes it and
  says how much room that gives back. A change is one step of the file system (two directories trade names, `renamex_np`
  with `RENAME_SWAP`), so there is a `system` at any moment, whenever the power goes. A new one is therefore made as a
  kept one first and changed to when it is whole. The app removes none by itself but the copy from before an update.
  What is shared (`folders`) is the person's and goes with none of them, so files can go across through a folder. A Quit
  while the guest shuts down for a change is a Quit, and nothing is changed; "Power Off", when the guest does not
  shut down, goes on with the change.
- **Whose image it may be.** `bundle.sh` refuses every guest unless `--developer` says that it is meant,
  and names what it knows to be wrong with it (the passwords of `DEV_ACCOUNTS`, another bake's key);
  `dmg.sh` refuses such a one too, and one that names the builder's home. The packed guest says whom it is
  for in a file beside it (`for`: `people`, or `a developer`); one that does not say `people` goes to
  nobody else, and one that says nothing neither. An image for people is one that `tools/build.sh` made
  with `FIRST_START=y`: it has no account and no system identity, and each copy asks for its owner at its
  first start (`docs/FIRST-START.md`). The pool is encrypted, so `pack-guest.py` goes by what its bake wrote
  down (`pool-contents`), and only if the pool is that bake's. The builder's home and source tree are in no
  file of such an image, for the compilers are told other names for them; nor is the public password, and the two
  boot provers that log in with it are left out. The bake looks for all three in whatever it stages, and ends if
  it finds one. What else such an image holds is a closed list (`tools/people-image.list`, vote M139): the system,
  Halcyon, the manual, DOSBox-X without games, and Go. No games' data, no test containers and no test program is on
  it; the packer asks the list once more of the ramfs, and so does `--check` of a packed one. The kernel and the ramfs say it for themselves
  (`thylacine.bin.for`, `ramfs.cpio.for`, with the digest of what it is said of), and `pack-guest.py` searches the
  ramfs once more for the password and for the words of the test levers.
- **What the disk's key protects.** Each person's pool has a key of its own, in a file beside it, and the cipher that
  stands two copies of a disk under one key (votes M148, M152; the
  passphrase that opens the pool, `docs/INSTALLER.md` section 7, is a later step). A home has a key of its own that only its user's passphrase or recovery phrase opens. What
  lies outside the homes is open to whoever has the folder; `Open me first.txt` says so, and that FileVault
  closes it.
- **The licences travel with what they are for.** The app's own (GPLv3) and the text of every crate that
  is linked into it are in the app's `Resources/licences`, put there by `macrunner/licences.py`, which
  fails on a crate without a text. The helper has its own set. `The system` beside the app's has those of what
  the guest holds: `licences.py --system` goes by the list of what people get, takes the crates of each Rust
  program from cargo, and has a table for the rest; it fails on a name that is in neither. DOSBox-X is a GPL
  program whose source is in this repository, and Stratum one with a repository of its own; the page beside the app
  names both. DOSBox-X is built without its files under the Affero GPL (`usr/ports/dosbox-x/patches/0009`).
- Signing: `codesign -s - --deep` is NOT enough for entitlements; sign inner binaries first,
  the helper with `--entitlements` (hypervisor only; no vm.networking, E2), then the app
  (P1). DMG (`macrunner/dmg.sh`): plain `hdiutil create -format ULMO` (lzma) with an Applications
  symlink and the page `Open me first.txt`; the script mounts what it made and checks it there.
- First launch: Gatekeeper refuses (quarantined, unsigned by an identity); the README and
  the DMG background say: open once, then System Settings > Privacy & Security > Open
  Anyway (P2). The app itself, once running, strips nothing.
- Updates (votes M7, M144): Sparkle 2, a pinned release that `macrunner/updates/sparkle.sh` thins to arm64
  and to what an app outside a sandbox uses. `bundle.sh --updates <public key> <feed>` puts it into the app
  with the feed's address and the key; an app made without them has neither, and never looks. The person is
  asked before the first look and before every install.
  - Both the feed and the archive have to be signed with the operator's EdDSA key, and the archive's signature
    is looked at before it is unpacked. Of the new app's own signature, which is ad hoc, Sparkle asks that it is
    whole. **There is no second way in without a Developer ID: with the private key lost, no app that is out
    can be updated again.**
  - It stays so. Sparkle by itself would read a feed with a bad signature after 20 days without a good one, so
    that an app with a Developer ID can change its key; the app forbids it
    (`SUSignedFeedFailureExpirationInterval` 0). A feed says which app it is for, and the app takes no other
    app's, though one key may sign for several (`SURequireFeedBundleIdentifier`).
  - The feed is a file of a GitHub release whose name stays the same, `mac-feed`, and has one version in it, the
    newest. That version's image is in a release of its own, `mac-<version>`. The operator, who has the key
    (Sparkle's `generate_keys` makes it, once; `sparkle.sh` leaves it in the build directory's `sparkle/bin`),
    makes both with `macrunner/release.sh <image> --disk <directory>` from what `dmg.sh` left and from the disk that
    `ls-kept-disk` made with the same guest, once that guest had started on the disk of every version that is out
    (`updates/kept-disk.sh fetch` gets those). It goes out with the version for the ones after it (`docs/SYSTEM-DISK-DESIGN.md` 7.7). Sparkle's `sign_update` signs, with
    the key in the operator's keychain; `updates/feed.py` writes the feed, and then reads feed and image as an
    app does, with the key that the app has in it. `release.sh` refuses an app that does not come from one commit
    alone (`bundle.sh` writes the commit into it; a changed file counts against it, and so does one that git does
    not know, or a tree that was at another commit when the build began), a guest that is of another commit or has
    a file server that no commit of Stratum's has (kernel, ramfs and pool each say it), a guest that is not for people, a version that is not higher than the one that is out, and an app
    with another key than the feed that is out is signed with: no app that is out would take it. It refuses as
    well without that disk, or with one of another guest, when something is at the image's address already, since a feed's signature fits one image alone, and
    when the feed's release is there without its feed: then nobody can tell what is out. It publishes nothing.
    Its last lines are one command that does, the image's part first, because the apps look at the feed.
  - **What a signature does not say is when.** Whoever has the network, or the account that the releases are in,
    can show an app an old feed for ever, and the app then says that it is the newest. No date in a feed is looked
    at. An older version is never installed over a newer one.
  - The new version takes the old one's place when that one has ended. Sparkle ends it by a Quit, so the guest
    shuts down first (4.8). Once the archive is fetched, Sparkle's installer looks at its signature, unpacks it
    and waits for the app's end. From there on nobody can take it back: Sparkle's window about it has one button
    and cannot be closed, and its "Skip This Version" is for one that is not fetched yet. The next version
    cannot go on with a machine that this one saved, so closing the window asks from then on: the machine shuts
    down, or the window stays. If the installer finds something wrong with the archive, nothing waits any more once
    the person has closed Sparkle's window about that: a question of the app's that says otherwise goes, and
    closing the window saves the machine again.
  - What becomes of the system at an update is M142's and M143's: the person's own goes on.
  - `macrunner/updates/test.sh` makes two versions and a key, has `release.sh` make the release, and the one
    version replaces itself by the other. It runs on a Mac that is nobody's; with `-` for the program it looks
    at the release alone, on any. Sparkle removes the quarantine from the installed update (P3).
    Whether macOS asks before an app that a person has put into Applications replaces itself (M-7) is still to
    be measured. If that is in the way, there is the in-app updater of P3.

### 4.8 Networking, audio, time, power, suspend

- Network: slirp `-netdev user` with `hostfwd` rules editable in the app (E2). No vmnet.
  libslirp makes the Mac's own loopback of the gateway's address (10.0.2.2), so any program
  in the guest could reach the servers on the Mac that listen for the Mac alone, which ask
  nobody who they are. The app turns that off (patch 0005); `tools/run-vm.sh` leaves it on,
  for a developer's own tests. A server on the Mac that listens on every interface is another
  matter: the guest reaches it at the Mac's address on its network, as every machine there does.
  The connection is the helper's, so the server sees it come from the Mac itself.
- Audio: alpha `-audiodev coreaudio` in the helper (E3); product `-audiodev dbus` -> the
  app's CoreAudio output unit so volume/device selection is the app's (F8).
- Time: `-rtc base=utc,clock=host`, so the machine's clock chip tells the Mac's time, also after
  a stop. The guest's kernel compares it with the CPU's counter once a minute, and at once when
  the chip's alarm rings, and steps its clock by what the machine missed (operator vote M146,
  ARCHITECTURE 22.6). The app does nothing for it. Measured with a machine that was stopped; a
  Mac that slept has not been measured (D7).
- Power: Quit -> QMP `system_powerdown` (4.4); guest-
  initiated shutdown -> QEMU exits -> XPC invalidation -> the window closes cleanly. Sleep
  ahead: `NSWorkspace.willSleepNotification` -> `/mnt/mac/power` event -> guest flushes;
  after it the guest's clock puts itself right.
- Closing the window puts the machine away (votes M4 and M145; `macrunner/app/src/saved.rs`, `seal.rs`).
  The app stops the machine and has QEMU write its memory to a socket that it hands over the
  monitor (`getfd`, `migrate fd:`), seals the stream as it comes (AES-256 in counter mode, an HMAC
  over each piece) and writes it to `system/state` beside the images. The key is made for this one
  state and is in the Mac's keychain; the keys of an open home are in that memory, so the plain
  stream is in no file. The next start gives QEMU `-incoming defer`, opens the state and has it read
  the same way, and `cont` lets the machine go on.
  - The order keeps what a person has. The state and its page (what it belongs to, and where the
    window was) are on the disk before QEMU ends, and the page gets its name when QEMU has ended, if both
    images are still what they were when the memory was out. So a crash before that leaves a machine that
    runs or a system that starts anew, and never a state beside disks that went on without it. Loading
    takes the page away, and has that on the disk, before the machine runs: a state is used once.
  - The compiler holds the app to that order: to run a machine takes a `Free`, which there is once no page
    is there, and to name a page an `Ended`, which there is once the app has let go of QEMU for good. QEMU is
    waited for before that, 6 s at most; one that takes longer let go of both images when the memory was out,
    and nobody can tell it to run. On the monitor's side a machine whose memory is out is not told to go on,
    and one that stopped for a reason of its own (the Mac's disk is full) is not put away: it goes on, or is
    asked about. So is one that QEMU does not have run again when it could not be put away.
  - A state belongs to the helper that wrote it (the SHA-256 of its program), the Mac's processor,
    the machine's arguments and both images, by their size and times. If one differs, or the file is
    damaged, the app starts the system from the beginning, which for the disk is a power cut at the
    moment of the save, and says so with the reason. The reason is in `system/state.lost` until it was
    said, so an app that ends before that says it at its next start. So does one that a Quit ended while the
    page could not be named. That is why no machine type with a version is named: another helper never loads it.
  - The same file is there from before the first byte of a state, and says then that the app ended before all of
    it was on the disk. It goes when the page has its name or the machine goes on. So the start after an app, a
    helper or a Mac that ended in the middle of a save tells what became of the machine. If the helper ends then
    and the app does not, the app says at once that what was open is lost.
  - What this Mac refuses now takes nothing away. The keychain is locked, or the person said no to its
    question: nothing starts, and the app asks. Try Again; Quit, and the state stays; or Start From the
    Beginning, unless what cannot be read is a disk that such a start needs too. It asks the same when the helper is ended while it reads the state, or the file does not read:
    only bytes that are not the state's own, and QEMU's word that it cannot load them, are for good. A state
    that is not read after 20 s is asked about too: Keep Waiting, or Start From the Beginning.
  - A test's run says where its keys go (`--state-keys <dir>`), and the names of those keys begin with
    `test-`. So a run on a person's home that looks in the other place does not take a key for one that is
    gone, and one that was told of no place does not start beside a machine that waits.
  - The keychain is the login keychain, a file on this Mac's disk that the Mac's login password opens. So
    what is saved, with the keys of the homes that were open, is as safe as that password. And the
    homes stay open: whoever opens the app while that person is logged in to the Mac is in the session,
    and no passphrase is asked for. Quit is what closes them.
  - `saved-keys` in the person's directory has the name of each key from before it is kept until the
    keychain has deleted it, so there is none that nobody knows of. The keys that no page names are deleted
    once the machine runs, on a thread of their own. What macOS does, measured on 2026-12-26 with two
    copies of the program that are signed apart, which is what an app and its next version are: it asks the
    person before the later one reads a key, and never lets it delete one (-25244). Such a key stays, and
    leaves the list; its state is gone, and it opens only a copy that somebody made of that. With the keychain locked macOS asks for
    its password at each of these calls, and the app stands still where it keeps or reads a key until that
    is answered.
  - No backup takes a state (`NSURLIsExcludedFromBackupKey`): it is as large as the guest's memory and new
    at every Close, and one that comes back from a backup has no key once it was used.
  - A state leaves 1 GB of the Mac's disk to everybody else. That is looked at before the window goes and after
    each 64 MB.
  - If the save fails, the window comes back with the reason and the machine goes on. A save that has
    not ended after 20 s brings the window back with a question: keep waiting, or cut the power.
  - The guest's clock is behind by the time away until its kernel looks at the clock chip, which it does once
    a minute (vote M146).
  - What the machine had to do with the outside ends: its connections through the network, and the
    files that were open over the line to the Mac. The line's mounts come back by themselves (4.4).
  - With OpenGL there is no save (E4): the window closes, the machine is paused and stays in memory,
    and a click in the Dock lets it go on. Quit wakes it to shut it down.
  - A system that `--boot` started, and an app without its own helper, have no state: closing the
    window is Quit there.

---

## 5. Per-Mac-generation support matrix

| | Intel (unsupported, vote M3) | M1 (2020) | M2 (operator) | M3 | M4 | M5 (2025) |
|---|---|---|---|---|---|---|
| accel | TCG only (D8) | HVF | HVF (measured) | HVF | HVF | HVF |
| in-kernel GICv3 (macOS 15+) | n/a | API chip-agnostic; UNVERIFIED on M1 | **works** (GICD_TYPER 0x0478001f, measured) | UNVERIFIED | UNVERIFIED | UNVERIFIED |
| nested virt (M3+, macOS 15+) | no | no | **no** (measured) | yes per series author | yes | UNVERIFIED |
| SME (QEMU 11.1, macOS 15.2+) | no | no | **no** (measured) | no | yes (SME2, no SVE) | UNVERIFIED |
| MTE to guest | no | no (HVF refuses, D4) | no | no | no | no |
| PAC / BTI / LSE | TCG `max` | PAC+LSE; BTI UNVERIFIED | PAC+LSE, **no BTI** (measured: `ID_AA64PFR1 = 0`) | UNVERIFIED | UNVERIFIED | UNVERIFIED |
| max IPA | n/a | UNVERIFIED | **36 bits** (measured) | UNVERIFIED | UNVERIFIED | UNVERIFIED |
| max vCPUs | host cores | UNVERIFIED | **64** (measured) | | | |
| 3D route 1 (ANGLE virgl) | yes (slow guest) | yes | yes | yes | yes | yes |
| 3D route 2 ICD | MoltenVK | MoltenVK | MoltenVK, KosmicKrisp (26.4) | both | both | both |
| min macOS for the product | -- | 15 (vote M3) | 15 | 15 | 15 | 26 ships with it |

The probe that fills the UNVERIFIED cells is M-1's C program (the M2 probe, extended
to print the ID registers from a scratch vCPU); it costs seconds per machine.

## 6. The HVF-only bugs: fix routes (from 3.8)

| symptom in the tree | nature | route | gate |
|---|---|---|---|
| a key held down wedges the serial console (freeze-172/flood-174 pinned to TCG) | guest PL011/cons bugs, fixed; nothing is lost under HVF | done; `nora-size.exp` holds keys down under HVF | M-2 |
| keys lost behind a client's GPU queue (H1) | the guest drained its input devices between GPU waits | done: an input thread in Lictor | M-9 |
| nora at 80x24, with stray keys (H2) | the guest gave up on an answer that came in pieces | done; `nora-size.exp` | M-2 |
| GICv2 only under HVF | a GUEST bug: a post-indexed store to `GICD_ICFGR` that no hypervisor can emulate (D1a) | fixed in the kernel (`arch/arm64/mmio.h` everywhere, gated); GICv3 now runs under HVF on QEMU 10.0.2 (emulated, ITS) and 11.1.3 (in-kernel, GICv2m with `its=auto`), and `run-vm.sh` declares `thylacine.msi` there | M-1, done |
| QEMU aborts on an access it cannot decode | `assert(isv)` in the fork's base (H4) | fork patch: report it and inject an external abort into the guest | M-2 |
| QEMU waits for ever for a vCPU, or a vCPU stands still | two defects of Hypervisor.framework, seen and reproduced; UTM's WFI race is gone upstream (H3) | done: the fork's patches 0006 and 0007 (4.6) | `leave.py` |

## 7. Scripture and coordination owed (before the code each item governs)

1. **This document**: the process model, the `/mnt/mac` protocol (ABI-bearing: file names
   and formats), the fork's patch queue policy, the packaging contract.
2. **ARCHITECTURE.md I-45 (line 5793)**: the host half's trusted set grows from
   "virglrenderer/Venus" to "virglrenderer + ANGLE + libepoxy + MoltenVK/KosmicKrisp + the
   render server + our QEMU patches"; keep RESERVED-NOT-ENFORCED, name the pieces, and add
   the rule that the render server runs out of process (the only isolation gain available).
3. **GPU-DESIGN.md 9.1/9.2 and 2.6**: 9.1's "nothing can be run locally" and 2.6's
   "macOS has neither" become historical once the fork exists; 9.2's threat-model revisit
   clause is triggered in one direction only (section 3.3 C7): record that the user's own
   guest is trusted by its owner, and that GL/Vulkan access for UNTRUSTED guest code (the
   browser) stays closed until virgl is sandboxed or the render server covers it.
4. **TOOLING.md 60-100 / 690-720 and DISPLAY-MODES.md**: a new display mode `app`
   (`-display dbus,p2p=on`), the GICv3-under-HVF flip, `run-vm.sh` growing the fork as an
   optional `THYLACINE_QEMU=` binary. (Done 2026-11-11: `THYLACINE_DISPLAY=app`, and `=dbus`
   with serial left live for tests; both drop `gpu-mmio0`, because a client is handed
   console 0. 2026-12-23: `THYLACINE_QEMU=`.)
5. **Lictor (Astra, `docs/handoffs/`)**: handle `VIRTIO_GPU_EVENT_DISPLAY` as `mode auto`
   (B5). **Corona**: the `snarf` file contract (E6). **Nocturne**: nothing changes for
   `-audiodev coreaudio`; the dbus audio route is a host-side swap.
6. **The new guest driver**: virtio-serial (device id 3) joins the warden's allowance
   table (I-34) and the launcher's `thylacine.virtio-pci-serial` token
   (`run-vm.sh:840-890` derives tokens from `-device`). It is an audit-trigger surface:
   its row lands with it. The launcher's rule names the device ID, so `virtio-serial-pci`
   must map to `thylacine.virtio-pci-console` (today it would give `serial`,
   `run-vm.sh:929-938`). The power-key driver of vote M12 joins the allowance table the same
   way, with its own row. The power control file of vote M16 is a kernel surface gated on
   the host owner: its audit-trigger row lands with it.
7. **`docs/ROADMAP.md`**: the arc's entry, and its bound: it takes no Phase 7 ship risk.
8. **`docs/TAPESTRY.md` and `usr/tapestryd` (main and corona)**: a position that follows
   motion from the mouse seeds the made-up deltas and makes none (4.2, the captured
   pointer). Later, with 4.4: the word by which a surface asks for the pointer.

## 8. Phasing

- **Alpha (window, 2D, input, resize, clipboard, one shared folder).** A1: fork v11.1.4,
  headless build with hvf + dbus-display + coreaudio + slirp; the in-kernel GIC
  boot (M-1). A2: the Rust app -- AppKit window, Metal layer, Unix.Map listener, keyboard/
  tablet input, fullscreen, menus; the helper an XPC service from the start (vote M1). A3: resize + HiDPI via SetUIInfo (A3a, the app tells the size; A3b, the guest takes a mode for any size told and follows a change: B5 as built). A4: the
  virtio-serial guest driver posting `/srv/mac`, newns's mount at `/mnt/mac` (vote M13), the
  app's 9P server with `snarf` and one shared folder under `folders/` (votes M5, M10, M11),
  and the power-key driver that Quit presses, with the power control file
  (votes M12, M16). A5: packaging -- ad-hoc signed
  bundle, DMG, the Open Anyway walkthrough; the first run makes the system. Exit: a stranger installs
  it from the DMG and uses Halcyon for an hour, retina-crisp, copy/paste both ways.
- **Beta (3D, audio in the app, suspend, updates).** B1: ANGLE + libepoxy + virglrenderer
  built and bundled; `egl_init` Darwin patch; `virtio-gpu-gl-pci`; IOSurface scanout
  interface; tapestryd's composed path measured against thyla-pi's numbers (M-4). B2:
  Sparkle updates (M-7). B3: suspend/resume + sleep/resume time sync (M-10). B4: `-audiodev
  dbus` -> app. B5: the HVF bug routes (section 6) closed with evidence.
- **Product.** C1: Venus (render server, MoltenVK/KosmicKrisp) when the guest client
  lands (M-5). C2: ProMotion pacing + refresh-rate EDID (M-6). C3: multiple shared
  folders over the app's 9P, `open`, policy UI. C4: per-generation matrix filled (M-1 on
  every Mac the team can reach).

## 9. Measurement plan for the M2 Air (each names its verdict)

M-1 **In-kernel GICv3 boot.** Build QEMU v11.1.3 (`--enable-hvf --enable-dbus-display
--enable-virtfs --enable-coreaudio --enable-slirp --target-list=aarch64-softmmu`, Homebrew
deps). Boot the ci image with `-machine virt,gic-version=3,its=off,accel=hvf
-cpu host` and `kernel-irqchip=on` (default for `virt-11.1`). Verdict: login reached; the
boot banner's GIC line says v3; `thylacine.msi` behaviour with GICv2m (no ITS) -- the MSI
tests pass or the launcher's `its` token logic needs the `3:*:hvf` case; full suite +
`ci-smp-gate` green under it; time-to-login vs emulated GICv2 (two runs each). Extend the
M2 probe to dump `ID_AA64{PFR0,PFR1,ISAR0,ISAR1,MMFR0,MMFR1,MMFR2,DFR0}` from a
scratch vCPU and record the M2's feature words for section 5.
**Ran 2026-11-10** (`aux-gate/macrunner/m1`, `m2`, `m3`; finding D1a). Login-level verdict:
the whole suite, 2442/0, four boots of four under the in-kernel GICv3 on the final build.
The banner's GIC line says v3. MSI: GICv2m with `its=auto`, none with `its=off`; the
launcher declares `thylacine.msi` for GICv3 under HVF with `its=auto` (f48fc214c), and the
four MSI tests run there. Boot to the marker 71.6 to
84.4 s against 72.5 to 79.0 s on the emulated GICv2: no wall-time difference at this
grain. The ID registers are in D4. Not run: `ci-smp-gate` under it (the full gate is held).

M-2 **The HVF wedge class under the new GIC.** Run `freeze-172.exp`, `flood-174.exp`,
`nora-demo.exp` with `THYLACINE_ACCEL=hvf` on the M-1 build, 10 boots each; then apply
UTM's WFI-kick patch and repeat. Verdict per scenario: pass count, and for nora a
reproduction log of the CPR handshake race (a hunt, not a count).
**Ran 2026-12-25** on QEMU 11.1.3 with its emulated GICv2, and the short form, `nora-size.exp`, on
the fork with the in-kernel GICv3 too. Both faults were one of a key press or of one start of nora,
so a guest that repeats those says more than ten boots. Nothing was lost of a key held for 10 s (300
of 300), of 300 and 1000 keys at once, of 200 typed ahead of a program that prints (ten times),
behind 20 floods of 80 and 20 of 300 arrows, or in nora. nora asked for the size of the terminal 48
times and was answered in one piece, a byte at a time, 400 ms late, late and a byte at a time, late
with the escape alone in front, and with the halves on both sides of its deadline: it took the size
48 times and read no byte of an answer as a key. The same nora with the input code of before June
took it 10 times. It lost 6 of 8 late answers that were sent in one piece: under HVF the line goes
quiet between two bytes by itself.

M-3 **D-Bus p2p + Unix.Map on macOS.** `-display dbus,p2p=on` + a 150-line zbus client
(socketpair, `getfd`/`add_client` over QMP with SCM_RIGHTS, `RegisterListener`,
`ScanoutMap`). Verdict: the fd mmaps (the mkstemp fallback) and pixels match a QMP
screendump; per-frame cost of `UpdateMap` -> Metal upload at 2560x1600 on a 60 Hz link
(ms/frame, %CPU of app and helper); input round trip (keystroke to echo) in ms.

**Ran 2026-11-10 and 2026-11-11, the part that needs no guest** (`macrunner/app/test/headless.sh`;
QEMU 10.0.2 and 11.1.3, unpatched, started `-S -nodefaults -display dbus,p2p=on -device
virtio-gpu-pci`, so no vCPU runs and the console shows QEMU's placeholder). The transport works
on macOS as built: the private D-Bus connection comes up over a socket pair handed in by QMP
`getfd` + `add_client` with EXTERNAL authentication (0.8 ms), `RegisterListener` is accepted, and
`Listener.Unix.Map` delivers the scanout as a file descriptor that maps (640x480, stride 2560,
pixman `0x20020888`). The mapped frame, and the app's own output read back from Metal at 1:1, are
each byte-identical to QMP `screendump`; so is the app's output when it does not advertise
`Unix.Map` and QEMU sends the pixels in `Listener.Scanout` instead. A deliberately flipped shader
turns the comparison red. Not shown by a grey-on-black placeholder: channel order and colour
management, which need a guest frame with colour. Owed under a lease: a real guest, damage rates,
key-to-damage time, the per-frame upload cost at 2560x1600.

Four things that run measured and the design did not say:

1. **QEMU's main loop calls the listener synchronously** (`ui/dbus-listener.c`: the proxies are
   made with `*_proxy_new_sync`, and `ScanoutMap` is `call_scanout_map_sync` with
   `DBUS_DEFAULT_TIMEOUT`). zbus 6 runs a connection on the thread that is inside `block_on` and
   has no thread of its own, so a listener whose thread sleeps stalls the VM: 5019 ms to the
   first frame with the probe's thread asleep, 1.3 ms with both connections on a thread parked in
   `block_on`. The app keeps one thread for D-Bus that does nothing else, and sends input from
   another so that the window's thread never waits for QEMU.
2. **A display link does not tick while the display sleeps** (0 ticks in 4 s with
   `CGDisplayIsAsleep` true; about 57 a second awake). Only presentation may hang off
   `NSView.displayLink`; anything that must happen regardless needs its own source.
3. **AppKit does not deliver a key-up while Command is held.** Reproduced through
   `NSApplication.sendEvent`: Command down, D down, D up, Command up reached QEMU as press 219,
   press 32, release 219, so the guest keeps D held. The app's `NSApplication` subclass hands that
   key-up to the event's window; the same script then gives press 219, press 32, release 32,
   release 219.
4. **The click that activates the window does not reach the guest** (`acceptsFirstMouse:` is NO
   by default; with YES the click arrives). Kept as AppKit has it.

And one thing reading the app's source found, which no well-behaved QEMU shows: **macOS grants a
shared mapping past the end of a file** (1 MiB of an 8192-byte file, measured) and faults on the
read, so `ScanoutMap`'s geometry is checked against the file's length before the map.

**Ran 2026-11-11 with a guest** (five boots in 16 minutes under one lease; the app at `c045b8f24`,
the Halcyon session image baked from `f003526d8`, QEMU 11.1.3, HVF, GICv3, an M2 Air on macOS
27.2.1). The guest's scanout is 2560x1600, stride 10240, pixman `0x20028888`, and maps. The app's
output read back from Metal is byte-identical to QMP `screendump` of the stopped guest in all four
comparisons: mapped, sent in the messages, in the product posture (`THYLACINE_DISPLAY=app`), and in
the boot the app itself sized (M-8). The frame has colour (an amber accent: red over blue in 0.3%
of the pixels sampled, blue over red in none, the same in both pictures), so the channel order is
settled against QEMU's own picture. Colour management is not: the panel was not measured. The
Mac's pointer wears the guest's (`pointer 64x64 hot 4,4 shown` in every leg, and what AppKit draws
of it was looked at). Upload cost at 2560x1600 on the mapped path in a settled session: 1.2 ms
average and 3.6 ms at worst over 87 frames (a frame 1.4 ms); sent in the messages, 1.0 ms over 37
smaller rectangles; in the product posture 1.4 ms, 12.5 ms at worst, over 32. Across a boot (the
app attached before the guest started) the average was 9.2 ms and one upload took 120 ms; what
that one waited for was not isolated. While the probe typed 18 keys the guest damaged about 6
rectangles and 10.6 megapixels a second. From a key sent over the display connection to the
guest's next damage: 7.5 to 42.2 ms, median 11.7. The connection is up in 2.4 ms and `ScanoutMap`
arrives 0.9 ms after the listener registers. Not measured: the CPU the app and QEMU use, a stream
of full frames at the display's rate, the making of a texture.

M-4 **virgl GL over ANGLE.** Build libepoxy (EGL only), ANGLE (from WebKit, UTM's
script), upstream virglrenderer; patch `egl_init` for Darwin; `-device
virtio-gpu-gl-pci -display dbus,p2p=on,gl=on`. Verdict: `tapestryd: gpu up ... virgl=1
capsets=N` in the boot log (the 4.5.9 control line); `tools/warp-host.sh composed` both
legs on the M2 (composed/direct fps vs thyla-pi's 93.1/112.7); `ls-gfx*` byte-identical.

M-5 **Venus on the M2.** virglrenderer `-Dvenus=true` with the render server in process
mode against (a) MoltenVK, (b) KosmicKrisp (macOS 26.4). Verdict: capset id 4 offered;
the Warp-6 V-0 feature word (`lo=0x3000001b` on Linux hosts) reproduced or explained;
blob mapping works only with the PCIe-window patch (`hostmem=256M`) -- record the
`virt_set_high_memmap` warning without it. Optional: build `rutabaga_gfx_ffi` with
gfxstream and try `-device virtio-gpu-rutabaga` -- a pass/fail that settles C5.

M-6 **IOSurface over XPC + pacing.** A helper XPC service creates an IOSurface, sends
`IOSurfaceCreateXPCObject`; the app looks it up and samples it under `NSView.displayLink`.
Verdict: zero-copy confirmed (no memcpy in the profile); latency from helper write to
glass on the 60 Hz panel and on a 120 Hz external display if one is available; the
link's rate follows the display the window is on.

M-7 **Signing, Gatekeeper, updates.** Ad-hoc sign an app bundle whose XPC helper carries
the hypervisor entitlement; `hv_vm_create` from the service succeeds; put the DMG through a
browser download (quarantine set) and record the exact Sequoia/Tahoe "Open Anyway" flow with
screenshots; install a Sparkle update signed with EdDSA and record whether an App
Management prompt appears and whether the updated app launches without a second Open Anyway.

M-8 **HiDPI chain.** After Lictor's re-probe lands: send `SetUIInfo(338, 211, 0, 0, 2560,
1600)` (200% at 2560x1600) and read the guest's `edid ... mm` boot line and the resulting
scale; resize the window and measure guest relayout latency (ms from `SetUIInfo` to the
first frame at the new size).

Measured so far, with no guest (2026-11-11; QEMU 10.0.2 and 11.1.3; `macrunner/app/test/as_guest.py`
reads the device over QEMU's qtest socket as a driver would): after `SetUIInfo(338, 211, 0, 0,
2560, 1600)` a device made 1024x768 answers `GET_DISPLAY_INFO` with 2560x1600, the detailed
timing of its EDID says 338x211 mm, and `events_read` has the display bit. The same holds on a
QEMU started with `-S` (status `prelaunch`): the timer that hands the size to the device is on the
real-time clock (`ui/console.c`, `qemu_console_set_ui_info`), not the machine's. So B4's QEMU half
is as read. The app now tells the size itself, as it attaches and after a resize (A3's app half;
339x212 mm for 1280x800 points, rounded where the probe's figures were cut off). A mode too large
for a detailed timing, 4200x700 points told by the app on this screen (8400x1400), comes back with
no preferred timing and `111x18 cm` for the 1111x185 mm told, on both QEMUs (the size leg since
round 3). What is left of
M-8 needs a guest: that Lictor boots at the size, the scale the guest takes from the
millimetres, and the latency of a follow, which waits for Lictor to follow the event.

**Measured 2026-11-11 with a guest** (the run under M-3). A size told before the guest starts is
the size it starts at. With the device made 1280x800 and no scale on the kernel command line, the
probe's `SetUIInfo(338, 211, 0, 0, 2560, 1600)` on a paused QEMU gives `tapestryd: edid 338x211
mm for 2560x1600 px`, `scale 200 (edid)` and `halcyond: session up 2560x1600`. With the app
attached to the paused QEMU in the probe's place (its window 1280x800 points on this screen) the
lines are `edid 339x212 mm`, `scale 200 (edid)` and `session up 2560x1600`, and the app's picture
of that session is QEMU's byte for byte. Left of M-8 then: the latency of a follow (measured
since; the paragraph after the next).

**And a defect, measured in the same run.** With the device made 3456x2160 (full screen on a
16-inch MacBook Pro), Lictor and tapestryd come up at that size (`scale 100`, from QEMU's own
EDID), the session's first full-screen surface cannot be allocated (`tapestryd:
t_dma_create_weave(89579520) failed -1`, 225 times in 18 s: three buffers against the kernel's 64
MiB a weave), `halcyond: FAIL session connect/create`, and QEMU shows "Display output is not
active". tapestryd's `mode` verb has refused such a size since 2026-07-23; the boot has no rule
for one. Read, not run: under 800x720 pixels, or over 4096x2160 in all, Lictor's own probe fails
(`Screen::new`), and Lictor is the keyboard and the pointer too. The app can reach both: a small
window on a screen with one pixel to a point, full screen on a larger panel. So can QEMU's own
windows and `xres`/`yres`. The fix is the guest's and belongs to this station's guest half: a mode
for any host size (the host's size over or times a whole number, the first whose surfaces can be
made).

**The guest's half, measured 2026-11-11 and 12** (A3b; QEMU 11.1.3, HVF, an M2 Air; the bare image
of 99cd8d55f and of 4dd462eb8). On the image from before it, a device of 640x400 and one of
5120x2880 each came up with no compositor (`gpu up` four times, never `serving`): what was read
above is measured. With it: 640x400 gives Lictor's trusted screen 1280x800 and a session at
640x400; 3456x2160 a session at 1728x1080 with no allocation refused; 5120x2880 the trusted screen
and the session at 2560x1440. The latency of a follow: with the probe telling `SetUIInfo(338, 211,
0, 0, 2560, 1600)` to a session running at 1280x800, the scanout is 2560x1600 214.3 ms later on the
first image and 282.2 ms on the second, on the probe's clock, one sample each; 150 ms of either is
the time the compositor waits after the last event (`QUIET_MS`). That is to the scanout of the new
size, not to a client's first frame at it, and two samples are not a distribution. The guest says
`mode 1280x800 -> 2560x1600` and `scale 100 -> 200 (mode)`. With the app in the probe's place its
window is followed as it attaches, and again after its content is set to 1000x640 points
(2000x1280), and the app's frame after that is QEMU's dump byte for byte; the same with the GPU's
driver on the interrupt line (`gpu PCI IRQ mode=Intx vector=65535`, by a local change that makes
`auto` the line; that branch is in no gate). What a fitted mode costs: full screen on a 14- or
16-inch MacBook Pro is a session of half as many pixels a side, because three buffers of a
full-screen surface pass the kernel's 64 MiB a weave at 5.59 megapixels (3024x1890 needs 65.4 MiB,
3456x2160 85.4). Whether to raise that bound is the kernel's question and is not decided.

M-9 **Input under load.** 120 Hz host autorepeat of a held key into a guest with a 0.6 s
GPU-busy client (H1's repro) on whatever fix corona's arc has by then. Verdict: lost
keys and lost releases (counts), seat parked or not. Also Cmd-Tab/Cmd-H/Cmd-Q routing in fullscreen with the
presentation options, with and without the optional event tap.
**Ran 2026-12-25, the part with the busy GPU** (`ls-graphical-keys-behind.exp` on the fork, 11.1.4
with virgl on ANGLE and the in-kernel GICv3; the keys come over QMP at 30 ms a character, which is
faster than a person). Every command line arrived whole: 6 of 6 with no client, 12 of 12 behind a
queue that is kept full for 60 s, 8 of 8 behind one with reads of the screen in it. The display's
synchronous commands missed their 500 ms 27 and 12 times meanwhile, and the queue of input events
never ran low.
**Ran 2026-12-27, the Command keys** (the app itself on GitHub's Macs, macOS 15 and 26, in front and
with the keyboard, its machine stopped before the guest; the keys posted by another process, as a
keyboard's are). Command-H, Command-` and Shift-Command-Q reach the machine, each key down and up
once, and macOS shows nothing. With the app's part taken out Command-` and Shift-Command-Q never
arrive, and Shift-Command-Q brings the question to log out. No permission is asked for and no
presentation option is set. Command-Tab, Command-Space and Shift-Command-3 to 5 are taken by macOS
before any app has them, unless the person has them sent to the guest (below).
**Ran 2026-12-28, with a menu of the app's open** (the same Macs, the menu opened by macOS's own keys
for it). Command-J does not reach the machine. Shift-Command-Q does not either: it closes the menu and
macOS asks whether to log out, as over any app. The keys after it are the guest's again. A chord held
for four repeats is one press. Not in this: a repeat from a keyboard that is held by hand, and full
screen.
**Ran 2026-12-29, View > Send Mac Shortcuts to Thylacine** (the same Macs and hand; vote M156). The
switch rests on `CGSSetGlobalHotKeyOperatingMode`, a call that is not in macOS's headers and that SDL
makes too. With it off Command-Space opens Spotlight. With it on Command-Tab, Command-Space,
Shift-Command-4 and Control-Up reach the machine, each key once, and nothing of macOS's shows. What
the call sets holds for the whole Mac: in a program that never takes it back, Command-Space does
nothing even with Finder in front (measured 2026-12-27). So the app has it in force only while its
window has the keys, and with Finder in front Spotlight opens again. An app whose main thread hangs
does not hear that another has come to the front; a thread beside it gives macOS its shortcuts back
after 3 s, and when the app answers again they are the guest's again. An app that is killed (SIGKILL)
leaves nothing: Spotlight opens. The mode is the one that leaves macOS the shortcuts for
accessibility; the one that takes those as well does the same for these keys. Not in this: an app
that is stopped whole (a debugger, SIGSTOP), which leaves the Mac without its shortcuts until it goes
on or is ended, and whether Option-Command-Escape opens its window while the switch is on.

M-10 **Suspend/resume and sleep.** `migrate "exec:cat > state"` under the in-kernel GIC
(vGIC vmstate), `-incoming` restore; the guest's monotonic and wall clocks before/after a
5-minute Mac sleep; a `date`-equivalent in the guest after resume with and without the
`/mnt/mac/time` resync.
**Ran 2026-12-25, the save and the restore** (the app's own machine on the fork, 11.1.4 without
virgl, in-kernel GICv3, 4 CPUs and 2 GiB on an M2 Air). As it is the machine is refused, for
`virtio-sound-device` alone, and the guest goes on. Without a sound device 463 MB were saved in
3.7 s at QEMU's default rate and loaded in 0.5 to 0.7 s. A `sleep` that was running ended on
time by the guest's own clock, the shell, `ps` and `/net` answered, and twelve copies of files
that were saved in their middle ended whole. The wall clock was behind by the time that the
machine was saved (68.8 s and 27.3 s): it is the boot's time plus the counter, and nobody steps
it. With patches `0012` to `0027` (4.6) the machine with its sound device was saved as well. A sound that was playing went on in the new machine, 5.8 ms
behind the place where it had stopped, and its player ended on time. A Mac that sleeps, and the
display of the app after a restore, are not in this.

M-11 **IPA / BAR fit.** `-device virtio-gpu-gl-pci,blob=on,hostmem=1G` on the 36-bit M2:
the `virt_set_high_memmap` outcome with and without UTM's PCIe-window patch.

M-12 **Size and startup.** The stripped fork + dylibs + ANGLE + ICD sizes; `hdiutil` DMG
size; the time the first run takes to make the system; click-to-login time (cold and warm).
**Ran 2026-12-28** (the app with a guest for people, an M2 Air with macOS 27.2, `test/hour.py`, which answers the
questions at once). The DMG has 211 MB; `dmg.sh` takes 70 s to make it. The app takes 283 MB of the disk, 251 of them
the guest and 22 the helper with its libraries. 12 s after the first start the system is made and has its owner, 16 s after it a
shell in Halcyon answers. The next start has the login, a shell and the files of the one before in 11 s. With nothing
going on Halcyon takes 0.8 percent of a processor in the app and 4 in the helper. Quit takes 0.3 to 0.7 s.

M-13 **Networking.** slirp throughput (iperf-equivalent through `hostfwd`), DNS, and
whether the guest's Weft stack needs anything slirp does not do (no ICMP, no inbound
without hostfwd).
**Ran 2026-12-29, the speed** (QEMU's user network, a listener on the Mac and `nc` in the guest, an M2 Air, 8 s
for each connection). 46 to 50 MB/s come into the guest and 25 to 30 go out of it. That is the whole way, `netd` and
`nc` included, not the user network alone. A connection stands 20 to 60 ms after the line was typed, and the prompt
is back at most 63 ms after the Mac's side has closed. Not in this: names, UDP and connections into the guest.

M-14 **Audio.** `-audiodev coreaudio` with virtio-sound: output latency and dropouts
(nocturne's own gate), then the same over `-audiodev dbus` -> CoreAudio in the app.

## 10. Risks

1. **The fork's maintenance load.** Every patch not upstreamed is rebased per release;
   the IOSurface/ANGLE patches cut across `ui/` and `hw/display/`, UTM's history shows
   ~17 patches held across years. Mitigation: upstream 1, 2, 4, 6, 7 of section 4.6 early;
   keep the queue in-repo with a rebase gate.
2. **ANGLE's build.** Built from WebKit's copy via xcodebuild (C2) -- a large, moving
   dependency with its own macOS-version churn (Firefox hit IOSurface and multi-device
   issues packaging it). Mitigation: pin the WebKit commit as UTM does; budget the first
   build as a chunk.
3. **36-bit IPA on the M2** (D5): without the PCIe-window patch, blob resources are dead.
4. **Guest changes on co-owned code** (Lictor's re-probe, corona's snarf policy, a new
   kernel driver) are coordination items with their own audit rounds.
5. **The trusted host half grows** (C7): virgl's unhardened GL path now sits behind a
   user-facing app. Not a user-vs-user threat (the guest is the user's), but the browser's
   GL access must stay closed.
6. **Gatekeeper UX**: an unsigned app is a two-step install and Apple keeps tightening it;
   a future macOS could remove Open Anyway. The decision is the operator's; the mitigation
   is the in-app updater keeping users on a bundle they already allowed.
7. **Sparkle on an ad-hoc app** (P3 UNVERIFIED).
8. **No Intel build** (vote M3): the four Intel models macOS 26 still supports get nothing.
9. **HVF races** (H2, H3): the product runs HVF always; every TCG-pinned scenario is a
   coverage hole the product cannot have.
10. **virglrenderer upstream's Darwin support is weeks old** (vkr_metal_helpers.m 2026) --
    expect churn; UTM's fork is the proven variant.

## 11. Decision record (the forks, as decided)

Voted forks carry their vote; the others stand as recommended, and the operator may
overturn any of them.

| fork | decided | by | rejected |
|---|---|---|---|
| F1 process model | QEMU fork as a bundled XPC service helper; D-Bus p2p over a socketpair passed by XPC; IOSurfaces as XPC objects | vote M1 | a plain `posix_spawn` child with deprecated global IOSurface IDs (UTM's way); QEMU linked in-process (GPLv2-only against GPLv3, no isolation, one VM per run) |
| F2 fork base | QEMU v11.1.x stable | vote M8 | UTM's `10.0.12-utm` tarball (older base, SPICE-shaped display code); master (a moving target) |
| F3 licensing | QEMU and our patches ship as a separate GPLv2 program with a source offer; app and guest driver GPLv3; no linking | vote M1 | a lawyer's opinion on linking a v2-or-later subset |
| F4 3D route | virgl GL over ANGLE first, Venus (MoltenVK; KosmicKrisp on 26+) second, one build | vote M2 | Venus only; Apple CoreGL in place of ANGLE (kept as a measured alternative, 4.3); gfxstream |
| F5 display transport | Unix.Map shared memory at alpha, an IOSurface scanout (new D-Bus interface, XPC object) at beta | recommended | IOSurface from day one; in-band `Update` pixels |
| F6 interop transport | 9P over a virtio-serial port, served by the app, mounted at `/mnt/mac`, shared folders inside it | vote M5 | folders via `-virtfs local`; 9P over TCP through slirp |
| F7 clipboard | `/mnt/mac/snarf` (a read from offset 0 takes the pasteboard's text, a write replaces it at close), used by the session's clipboard broker under corona's policy; no change counter in version 1; its qid version is the Mac's change count since vote M159 (2026-12-29) | votes M11 (2026-11-13; recommended 2026-11-10 with `snarfseq`), M159 | QEMU's D-Bus Clipboard interface (it bypasses the guest's broker); a `snarfseq` counter now |
| F8 audio | `-audiodev coreaudio` in the helper at alpha; `-audiodev dbus` to the app at product | recommended | dbus from day one; coreaudio for good |
| F9 floor | Apple silicon, macOS 15+; no Intel build | vote M3 | macOS 12+ with the emulated GICv2 fallback; a universal binary with a TCG Intel slice |
| F10 updates | Sparkle 2 with EdDSA, pending M-7 | vote M7 | an in-app updater (the fallback if M-7 fails); none |
| F11 windowing | objc2 AppKit, raw Metal, `CAMetalLayer` | recommended | winit and wgpu |
| F12 key capture | a local monitor, plus presentation options in fullscreen; an optional full-grab event tap behind Input Monitoring | vote M6 | always require the permission; never capture system chords |
| F13 close | Close suspends to disk (migrate to file); Quit shuts down | vote M4 | Close asks to shut down; Close keeps the VM running hidden |
| F14 HVF bug fixes | in the guest for H1 and H2, in the fork queue for H3, all gated by M-2 and M-9 before beta | recommended | a beta that ships around them |
| F15 scripture | this document, plus the I-45, GPU-DESIGN and TOOLING amendments of section 7, each before the code it governs | recommended | folding it into GPU-DESIGN and TOOLING |
| F16 the pointer's path | QMP `input-send-event` on the monitor the app attached through; the launcher binds the tablet to `gpu0` (4.2) | aux, 2026-11-12, under the 2026-09-01 authorization | the display connection's `SetAbsPosition` and `RelMotion` (a console has one mode); binding the tablet and nothing else; HMP `mouse_set` at each capture (UTM) |
| F18 the sessions' way to the one port | channels: the virtio-serial driver frames the port into one channel per connection and posts `/srv/mac`; login mounts it at `/mnt/mac` in each session; each is its own 9P2000.L session, attached as that user, at `/srv`'s message size (4.4) | vote M10 (2026-11-13) | one pipe-pair mount for the graphical session, haul's model (4 KiB messages, one session); a 9P multiplexer inside the driver (a 9P parser and fid/tag rewriting in a driver) |
| F19 the tree's version 1 | `snarf` and `folders/<name>/`; `display/` dropped (virtio-gpu carries the size and the scale); `power`, `time` and `open` later, as additions (4.4). `keymap` came as one (vote M154, 2026-12-29) | vote M11 (2026-11-13) | all of the 2026-11-10 draft at once; drawterm's `/mnt/term` shape (`dev/snarf`) |
| F20 Quit's request | the `virt` machine's power button: QMP `system_powerdown`, the device tree's gpio-keys `KEY_POWER` on the PL061, a new guest power-key driver, an orderly shutdown (4.4) | vote M12 (2026-11-13) | a verb on the interop line (power control in the interop ABI); a `session` file in `/mnt/mac` (a system action on a per-session tree) |
| F21 the session's mount | login starts every session program through newns, spawned as the user; newns opens `/srv/mac`, so the attach carries the user, mounts it at `/mnt/mac`, then execs the session program in place (4.4). It replaces F18's "login mounts it" | vote M13 (2026-11-14) | ut and halcyond each mounting it first; a kernel attach flag letting a CAP_SET_IDENTITY holder stamp a chosen principal |
| F22 a read-only folder's refusal | the app answers EROFS and reports the folder's modes without write; the guest's kernel, which checks modes, refuses an ordinary user's change with EACCES before the app sees it; EROFS answers what the kernel passes on (4.4) | vote M14 (2026-11-14) | the app keeping the write bits, so every change reaches it and answers EROFS; a read-only mount flag in the guest |
| F23 a move across devices | the kernel answers EXDEV for a rename between two devices, and `mv` copies and removes; libthyla-rs names EROFS, EXDEV, EFBIG and ENAMETOOLONG (`docs/ERRORS.md` rows, with the change) | vote M15 (2026-11-14) | the names only; leaving EINVAL and the bare numbers |
| F24 power-off | a kernel control file only the host owner can open (`off` -> PSCI `SYSTEM_OFF`, `reboot` -> `SYSTEM_RESET`), written in userspace after the sessions are ended and stratumd is halted; the power-key driver does all of it itself (4.4) | votes M16 (2026-11-14), M131 (2026-12-25) | a power syscall; the key driver sending a note to the service supervisor |
| F25 who may power off | a fork-grantable right of its own, `CAP_POWER` (bit 15), for the power-key driver, beside `CAP_HOSTOWNER`; an imperium may confer it (`docs/POWER-DESIGN.md` 2) | votes M124 (2026-12-24), M132 (2026-12-25) | the host owner alone, which no program that the system starts can be; every process of the system's identity |
| F26 the sessions at Quit | every login session ends first, and with it every program of a user's; unsaved work is lost, as at a logout (`docs/POWER-DESIGN.md` 4) | vote M125 (2026-12-24) | no session is ended: what a program has not closed or synced is lost; login ending its own session, a third axis on the kill gate |
| F27 a newer guest in a newer app | the old system stays and a new one is made beside it when the person asks; either can be gone back to (4.7). For the test versions only | vote M142 (2026-12-25) | going on with the old one for ever; writing the new files into the person's pool |
| F17 capturing the pointer | the person's chord, Control-Command-G, now; a surface's own request once the guest can reach the app (4.2, 4.4) | aux, 2026-11-12, under the 2026-09-01 authorization | capture on a click or on full screen; a chord of modifiers alone; motion straight from the device |

## 12. What was not read, and what is UNVERIFIED

Not read: QEMU's `ui/spice-*` (we do not use SPICE); UTM's Swift renderer beyond the files
cited; Mesa's gfxstream and crosvm's rutabaga READMEs (Anubis / 404); the QEMU 11.0/11.1
wiki changelogs (Anubis) -- the source tree stood in; Apple's HTML docs where the JSON
endpoint was empty (hv_gic_create page -- the SDK header stood in); Thylacine's kernel
virtio transport code beyond `sys_attach_9p` (E1); `docs/AUDIT-TRIGGERS.md` beyond
grep. UNVERIFIED and how to settle: rutabaga/gfxstream on macOS QEMU (M-5 optional);
per-generation ID registers and IPA sizes on M1/M3/M4/M5 (M-1's probe on those Macs);
`kIOSurfaceIsGlobal` still functional on macOS 26 (irrelevant if F1(a)); the App Management
prompt for a self-updating ad-hoc app (M-7); the guest counter across a sleep of the Mac (M-10);
whether `-display dbus,gl=on` has any further macOS-specific trap after `egl_init` (M-4);
QEMU's exact deployment-target floor for v11.1 (`__builtin_available` guards suggest 12+;
the policy doc gives no number); app size (M-12); whether UTM has sent its PCIe-window and
WFI patches upstream (check qemu-devel before carrying them); that holding the Mac's
pointer and putting it back ask no permission on the macOS this runs on (a person
capturing once settles it: no test does it, because it would take the pointer from
whoever is at the Mac).

## 13. Evidence index (short form; full citations inline above)

- QEMU: `LICENSE:8-19`; `system/main.c:58-93`; `meson.build:230-238,1289,1408-1412,
  1792-1805,2394-2400,4413`; `hw/display/meson.build:79-112`; `ui/dbus-display1.xml`;
  `ui/dbus.c:206-215,286-335`; `ui/dbus-listener.c` (11.1) `:536-572,831-839,1138`;
  `ui/egl-helpers.c:702-730`; `ui/cocoa.m:744`; `util/memfd.c:108-131`;
  `hw/display/virtio-gpu.c:287-296,672`; `hw/display/virtio-gpu-base.c` (11.1) `:63-79,
  111-124`; `accel/hvf/hvf-all.c:99-115`; `target/arm/hvf/hvf.c` (10.1) `:863-919`, (11.1)
  `:626,701,1168-1230,1311-1360`; `hw/arm/virt.c` (11.1) `:2717-2724,2771-2802,2898-2901,
  2493-2516,3017-3020,4111-4118,4449-4457`; `hw/intc/arm_gicv3_hvf.c:785-811`;
  `qemu-options.hx` (11.1) `:2300-2314`; `docs/about/build-platforms.rst`.
- UTM: `QEMUHelper/*`, `QEMULauncher/Bootstrap.c:15-45,92-120`, `*.entitlements`,
  `scripts/build_dependencies.sh:712-800`, `patches/sources`,
  `patches/qemu-10.0.12-utm.patch` (subjects; `:124-150,311-326,369,423,552-575,
  4464-4486`), `Platform/macOS/Display/VMDisplayQemuMetalWindowController.swift:142,645-667`,
  `VMMetalView.swift:343`, `VMDisplayWindow.swift:180-184`; CocoaSpice `CSDisplay.m:474-480`;
  GitHub releases v5.0.0, v5.0.2, v5.0.6, v5.0.8.
- virglrenderer: `meson.build:58,311-313,371-407`, `src/meson.build:234`,
  `src/venus/vkr_device_memory.c:355-366`, `vkr_physical_device.c:316-364`,
  `server/render_socket.c`, `COPYING`; UTM fork `meson_options.txt` (neptune).
- qemu-display: `Cargo.toml`, `qemu-display/src/display.rs:134-205`,
  `console_listener.rs:40-85`.
- Apple: SDK headers `hv_gic.h`, `hv_vm_config.h`, `hv_sme_config.h`, `IOSurfaceAPI.h:27-30`,
  `IOSurfaceRef.h:101,340-346`, `CVDisplayLink.h:51`; developer.apple.com JSON for
  `com.apple.security.hypervisor`, `com.apple.vm.networking`, `NSView.displayLink`,
  `PresentationOptions.disableProcessSwitching`; news 2024-08-06 (Sequoia Gatekeeper);
  support 102445.
- Others: MoltenVK Runtime User Guide; docs.mesa3d.org KosmicKrisp; LunarG/Khronos/
  Phoronix KosmicKrisp announcements; Sparkle documentation + `SUFileManager.m`;
  patchew.org HVF vGIC series v1-v20; crates.io API for objc2-*, zbus, winit; WWDC 2025
  Intel-last coverage.
- Tree: `docs/TOOLING.md:72,95,699-720`; `docs/GPU-HOST-SETUP.md:1-47`;
  `docs/GPU-DESIGN.md:176-196,1396-1480,2975-3023`; `docs/ARCHITECTURE.md:5793`;
  `docs/HALCYON-SCALE.md:51-97`; `docs/HALCYON-INTERACTION.md:20-27,56`;
  `tools/run-vm.sh:326-440,474-476,536-612,840-890`; `tools/interactive/{freeze-172,
  flood-174,nora-demo}.exp` headers; `usr/lictor/src/backend/gpu.rs:444-464`;
  `usr/lib/libthyla-rs/src/territory.rs:168-181`; `kernel/syscall.c:2648-2651,9127-9146`;
  `docs/ROADMAP.md` 3.5; OPEN-BUGS 2026-11-05 (the bug queue).
- Measured on the M2, 2026-11-10: hv_gic works, IPA 36, 64 vCPUs, no EL2,
  no SME; Homebrew QEMU 10.0.2's devices/displays/accels/audio; rustc 1.97.1.

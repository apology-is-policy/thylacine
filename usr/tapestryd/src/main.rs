// /tapestryd -- the compositor: the GPU/input owner + the /dev/tapestry 9P
// server (Tapestry G-3, stage 0; TAPESTRY.md section 18, the V1 vote:
// tapestryd-minimal owns scanout from day 0, one fullscreen surface class,
// Aurora arrives later as an ordinary client of the SAME protocol).
//
// The warden binds this binary to BOTH graphics-path PCI functions --
// `virtio-pci:16` (GPU) + `virtio-pci:18` (keyboard) -- via the manifest
// `gather` mode (section 18.7: "its allowance carries all its devices"; the
// warden's per-node loop gathers the matches into ONE grant/Proc, so the
// I-34 allowance narrows to exactly these functions). `lifecycle =
// persistent`: probe brings both devices up, serve posts /srv/tapestry +
// signals READY + runs the compositor loop forever. The RW-7 proc-death
// quiesce is the teardown story: a tapestryd crash resets its virtio
// devices (scanout blanks until a restart re-inits -- the crash contract's
// visible half) and the R2-F3 kernel reaper force-reclaims any orphaned
// client weave mappings after a bounded grace.
//
// WHY PCI for BOTH devices (the G-1 measured rule): all six populated
// QEMU-virt virtio-mmio slots share ONE page-exclusive 4-KiB page whose
// lifetime belongs to stratumd; a second persistent claimant is
// structurally impossible (boot-fatal starvation, measured). Resident
// drivers ride per-function PCI BARs; the MMIO GPU + keyboard stay wired
// for the one-shot kernel-test probes (P4-L / P4-K).
//
// The absorbed G-1 gpud scaffold retires in the same chunk (one exclusive
// claimant per function).
//
// Diagnostics go to the console (t_putstr); stdout is the warden's
// readiness pipe and carries EXACTLY the one READY line.

#![no_std]
#![no_main]

extern crate alloc;

#[global_allocator]
static GLOBAL_ALLOCATOR: libthyla_rs::alloc::ThylaAlloc = libthyla_rs::alloc::ThylaAlloc;

/// Console-direct diagnostics (T_SYS_PUTS) -- visible regardless of fd
/// wiring; stdout is reserved for the readiness line.
macro_rules! say {
    ($($a:tt)*) => {{
        let mut s = alloc::format!($($a)*);
        s.push('\n');
        let _ = libthyla_rs::t_putstr(&s);
    }};
}

// `chords`, `keymap` and `pane` live in the LIB half (src/lib.rs) so they are
// host-testable; these are the bin-only modules, which syscall.
mod gpu;
mod input;
mod server;
mod seat_coordinator;

use alloc::vec::Vec;

use libdriver::driver::{run, Driver};
use libdriver::resource::BoundResources;
use libdriver::Error;
use libthyla_rs::hardware::PCI_BAR_VA_STRIDE;
use libthyla_rs::io::Write;
use libthyla_rs::time::Instant;
use libthyla_rs::{
    t_close, t_open, t_poll, t_read, t_srv_accept, t_walk_create, TPollFd, T_OPATH, T_OREAD,
    T_POLLHUP, T_POLLIN, T_WALK_OPEN_FROM_ROOT,
};

use crate::input::{
    InputDev, RawInputEvent, ABS_X, ABS_Y, BTN_LEFT, EV_ABS, EV_KEY, EV_REL, EV_SYN, REL_WHEEL,
    REL_X, REL_Y,
};
use crate::server::{Comp, Conn, MAX_CONNS, MAX_WARP_CONNS, ROOT_TAPESTRY, ROOT_WARP};
// The listeners, the conns, one watch per pane, and the broker's news.
const _: () = assert!(MAX_CONNS + 2 + libhalcyon::layout::MAX_PANES + 1 <= 64);
use lictor::proxy::news::{self, Watch};
use tapestryd::epoch::{Reading, SeatEpoch};
use tapestryd::frame_clock;
use tapestryd::pointer::{self, Ptr, Tablet};
const _: () = assert!(
    pointer::EV_SYN == EV_SYN && pointer::EV_KEY == EV_KEY && pointer::EV_REL == EV_REL
        && pointer::EV_ABS == EV_ABS && pointer::ABS_X == ABS_X && pointer::ABS_Y == ABS_Y
        && pointer::REL_X == REL_X && pointer::REL_Y == REL_Y && pointer::REL_WHEEL == REL_WHEEL
        && pointer::BTN_LEFT == BTN_LEFT
);
use tapestryd::keymap::{self, Mods};

// =============================================================================
// User-VA layout (driver-private): the BAR windows + the device rings; the
// weave mappings bump-allocate from 0x0240_0000 (server.rs).
// =============================================================================

const GPU_BAR_WINDOW_VA: u64 = 0x0080_0000;
const KBD_BAR_WINDOW_VA: u64 = 0x00E0_0000;
const GPU_RING_VA: u64 = 0x0150_0000;
// Warp-6 V-1: the one-page backing for the guest-blob probe, in the gap
// between the ring's end and the keyboard DMA. Mapped only transiently inside
// Gpu::probe (created, the blob unref'd, the page unmapped, all before probe
// returns), so it never coexists with a steady-state mapping -- but it still
// gets a non-overlapping fixed VA, asserted below.
const GPU_BLOB_PROBE_VA: u64 = 0x0151_0000;
const KBD_DMA_VA: u64 = 0x0152_0000;
// The tablet's windows (G-7c): its eventq page above the keyboard's, its
// 6-BAR window above the whole DMA region (the KBD-window..GPU-ring gap
// is only 1 MiB -- too small for a 6 MiB BAR window).
const TAB_DMA_VA: u64 = 0x0153_0000;
const TAB_BAR_WINDOW_VA: u64 = 0x0160_0000;
// The mouse function (relative pointer): its eventq page above the
// tablet's, its 6-BAR window above the tablet's window -- which pushed
// the weave bump-allocator base to 0x0240_0000 (server.rs).
const MOUSE_DMA_VA: u64 = 0x0154_0000;
const MOUSE_BAR_WINDOW_VA: u64 = 0x01C0_0000;
// The GPU fenced lane (Warp-2d): 4x64 KiB submit slots + a response page,
// in the gap between the mouse BAR window's end and the weave base. Mapped
// only on virgl devices (Gpu::probe).
const GPU_FLANE_VA: u64 = 0x0220_0000;

// Idle throttle (residual-2: the ~16% compositor idle cost). The FRAME clock
// is a fixed-rate tick that wakes every visible surface -- at 60 Hz a wholly
// idle console still wakes tapestryd AND aurora 60x/sec (each wake pays an HVF
// deep-park vCPU resume). When neither INPUT nor sustained PRESENT pressure has
// been seen for IDLE_AFTER_MS, drop the effective tick to IDLE_HZ; the next
// keyboard/tablet/mouse event snaps it back to the ctl rate. Activity is input
// OR Comp::animating() -- >= ~8 Hz of well-formed presents over a two-bucket
// sliding window (#164): a game holding a key emits no further input events,
// so input-only throttling flapped a paced GLQuake between 60 and the 15 Hz
// tick x the SDL pacer's 50 ms bound (~30 fps, A/B-measured 28.7 quiet vs 61.3
// with one injected input per 100 ms). Bare presents still don't count -- only
// SUSTAINED, SCREEN-CHANGING pressure (hidden-surface presents are filtered in
// note_present -- audit F1): aurora's ~2 Hz cursor blink sums to <= 2 per
// window pair, margin 2 under the threshold, so a quiet console throttles
// exactly as before (re-measured on this build: idle mean 7.2%; the
// DISCRIMINATING witness is `THYLACINE_IDLE_STRICT=20 tools/ci-idle-gate.sh` --
// the gate's default 80% threshold catches spins, not throttle regressions,
// audit F4). The floor
// is bounded by two poll-mode costs -- the keyboard is drained once per pass
// (so first-key-after-idle latency is one idle period) and aurora polls
// /dev/consdrain once per FRAME (so console-output latency during idle is one
// idle period); IDLE_HZ = 15 keeps both <= ~67 ms (imperceptible-to-mild for
// the FIRST event after true idle, then 60 Hz) while cutting the steady idle
// wakes 4x. Disabled under test-mode (the frozen clock is ctl-driven). See
// docs/reference/139-tapestryd.md "Idle throttle".
const IDLE_HZ: u32 = 15;
const IDLE_AFTER_MS: u64 = 1000;
// I-6: a serve pass longer than this is said under test-mode. At IDLE_HZ the
// poll is bounded to ~67 ms, so anything past 250 ms means the loop was held
// somewhere -- the only condition under which the input eventq can
// run out of descriptors between drains.
#[cfg(feature = "test-mode")]
const SLOW_PASS_MS: u64 = 250;

const _: () = {
    assert!(GPU_BAR_WINDOW_VA + 6 * PCI_BAR_VA_STRIDE <= KBD_BAR_WINDOW_VA);
    assert!(KBD_BAR_WINDOW_VA + 6 * PCI_BAR_VA_STRIDE <= GPU_RING_VA);
    assert!(GPU_RING_VA + (gpu::RING_DMA_SIZE as u64) <= GPU_BLOB_PROBE_VA);
    assert!(GPU_BLOB_PROBE_VA + 0x1000 <= KBD_DMA_VA); // one page
    assert!(KBD_DMA_VA + (input::INPUT_DMA_SIZE as u64) <= TAB_DMA_VA);
    assert!(TAB_DMA_VA + (input::INPUT_DMA_SIZE as u64) <= MOUSE_DMA_VA);
    assert!(MOUSE_DMA_VA + (input::INPUT_DMA_SIZE as u64) <= TAB_BAR_WINDOW_VA);
    assert!(TAB_BAR_WINDOW_VA + 6 * PCI_BAR_VA_STRIDE <= MOUSE_BAR_WINDOW_VA);
    assert!(MOUSE_BAR_WINDOW_VA + 6 * PCI_BAR_VA_STRIDE <= GPU_FLANE_VA);
    assert!(GPU_FLANE_VA + (gpu::FLANE_DMA_SIZE as u64) <= 0x0240_0000);
};

/// Post /srv/tapestry (9P-mode; the ptyfs/netd post idiom). Requires the
/// MAY_POST_SERVICE bit the warden confers on persistent drivers.
fn post_srv_tapestry() -> Result<i64, ()> {
    let srv = unsafe { t_open(T_WALK_OPEN_FROM_ROOT, b"/srv".as_ptr(), 4, T_OPATH) };
    if srv < 0 {
        return Err(());
    }
    let listener = unsafe { t_walk_create(srv, b"tapestry".as_ptr(), 8, T_OREAD, 0) };
    unsafe { t_close(srv) };
    if listener < 0 {
        return Err(());
    }
    Ok(listener)
}

/// Post /srv/warp -- the GPU seam's own tree (Warp-2c; GPU-DESIGN section
/// 5: tapestryd hosts the GPU service because warden binding is one
/// exclusive claimant per virtio function). Two posts from one Proc are
/// kernel-supported (no per-Proc service cap; both tombstone together at
/// this Proc's death).
fn post_srv_warp() -> Result<i64, ()> {
    let srv = unsafe { t_open(T_WALK_OPEN_FROM_ROOT, b"/srv".as_ptr(), 4, T_OPATH) };
    if srv < 0 {
        return Err(());
    }
    let listener = unsafe { t_walk_create(srv, b"warp".as_ptr(), 4, T_OREAD, 0) };
    unsafe { t_close(srv) };
    if listener < 0 {
        return Err(());
    }
    Ok(listener)
}

/// HALCYON-SCALE 3 (SC-5): the platform's scale declaration off the kernel
/// command line -- `/hw/chosen/bootargs` (QEMU's -append; the channel joey's
/// opt-outs and aurora's display mode already read). None when the file is
/// absent or unreadable, when the read FILLS the buffer (a token cut at the
/// end must never parse as a shorter valid percent), or when the token's
/// value is not one of the five (said once).
/// The SYSTEM theme file, read once at startup (HALCYON-THEME 3.4).
///
/// tapestryd is system-spawned, so the USER's file cannot reach it by being
/// read -- a user's home is that user's, and this process is not them. The
/// user tier arrives as a PUSH from their declared session instead, over the
/// `theme` ctl verb, which is why the display and the content can agree at
/// all.
///
/// Refused-or-absent is not fatal: the built-in stands, loudly if a file was
/// there and would not load.
fn system_theme() -> libhalcyon::instrument::Bundle {
    // The system profile word first, then the system theme file: since I-1
    // the compositor holds a BUNDLE (HALCYON-INSTRUMENT 4.1), no user tier.
    let profile = read_system_file(libhalcyon::instrument::SYSTEM_PROFILE_PATH, "profile");
    let text = read_system_file(libhalcyon::theme::SYSTEM_THEME_PATH, "theme");
    let r = libhalcyon::instrument::resolve_bundle(libhalcyon::instrument::Sources {
        system_profile: profile.as_deref(),
        system_file: text.as_deref(),
        ..Default::default()
    });
    for n in &r.notes {
        say!("tapestryd: {}", n);
    }
    say!(
        "tapestryd: theme {} ({:?}, {:?}); profile {} ({:?})",
        if r.name.is_empty() {
            "built-in"
        } else {
            &r.name
        },
        r.theme_tier,
        r.schema,
        r.bundle.profile.word(),
        r.profile_tier
    );
    r.bundle
}

/// One system file, whole, or `None`: absent (4.1, one line said, since an
/// absent path is otherwise indistinguishable from a read that never ran --
/// measured: this left NO trace in the first gate capture) or not UTF-8.
fn read_system_file(path: &str, what: &str) -> Option<alloc::string::String> {
    // SAFETY: SVC wrappers over a path literal and an owned buffer.
    let fd = unsafe { t_open(T_WALK_OPEN_FROM_ROOT, path.as_ptr(), path.len(), T_OREAD) };
    if fd < 0 {
        say!("tapestryd: {} built-in (no {})", what, path);
        return None;
    }
    // One byte past the cap, so a file AT the cap is distinguishable from one
    // that was cut: the loader refuses anything over it, and a short read
    // that filled the buffer would otherwise be a valid truncated prefix.
    let mut buf = alloc::vec![0u8; libhalcyon::theme::THEME_MAX + 1];
    let mut got = 0usize;
    loop {
        let n = unsafe { t_read(fd, buf.as_mut_ptr().add(got), buf.len() - got) };
        if n <= 0 {
            break;
        }
        got += n as usize;
        if got == buf.len() {
            break;
        }
    }
    unsafe { t_close(fd) };
    buf.truncate(got);
    match alloc::string::String::from_utf8(buf) {
        Ok(t) => Some(t),
        Err(_) => {
            say!("tapestryd: {} is not utf-8; the built-in {} stands", path, what);
            None
        }
    }
}

fn declared_scale() -> Option<u16> {
    // SAFETY: SVC wrappers over a path literal and an owned buffer.
    let fd = unsafe { t_open(T_WALK_OPEN_FROM_ROOT, b"/hw/chosen/bootargs".as_ptr(), 19, T_OREAD) };
    if fd < 0 {
        return None;
    }
    let mut buf = [0u8; 1024];
    let n = unsafe { t_read(fd, buf.as_mut_ptr(), buf.len()) };
    unsafe { t_close(fd) };
    if n <= 0 {
        return None;
    }
    if n as usize >= buf.len() {
        say!("tapestryd: bootargs longer than {} bytes; a scale declaration is ignored", buf.len());
        return None;
    }
    match libhalcyon::scale::declared_scale(&buf[..n as usize]) {
        libhalcyon::scale::Declared::Scale(p) => Some(p),
        libhalcyon::scale::Declared::Invalid => {
            say!("tapestryd: thylacine.scale ignored: not one of 100/125/150/175/200");
            None
        }
        libhalcyon::scale::Declared::None => None,
    }
}

/// Test lever: `thylacine.test-latch-dead` on the kernel command line arms
/// lictor to stall the engine when a 97x89 surface retires, at trusted
/// takeovers, and at one composition health step -- the state a GPU command
/// missing its synchronous deadline leaves -- so a gate can watch the
/// compositor ride it out. Per boot, and set by whoever boots the machine.
#[cfg(feature = "test-mode")]
fn latch_dead_declared() -> bool {
    bootarg_declared(lictor::gpu_api::TEST_LEVERS_WORD)
}
/// Test lever: `thylacine.test-latch-chained` has lictor make each of the next two
/// trusted takeovers wait twice in series, the second wait outlasting the takeover's
/// bound from the chord (vote 80).
#[cfg(feature = "test-mode")]
fn latch_chained_declared() -> bool {
    bootarg_declared(lictor::gpu_api::TEST_CHAINED_WORD)
}
/// Test lever: `thylacine.test-latch-restore` has lictor refuse the next trusted
/// episode's rebind of this compositor's frame, so the seat returns to a blank output.
#[cfg(feature = "test-mode")]
fn latch_restore_declared() -> bool {
    bootarg_declared(lictor::gpu_api::TEST_RESTORE_WORD)
}
/// Test lever: `thylacine.test-bringup-death` ends this compositor before it serves for
/// as long as the device offers Vulkan, so its warden restarts the broker with it.
#[cfg(feature = "test-mode")]
fn bringup_death_declared() -> bool {
    bootarg_declared(b"thylacine.test-bringup-death")
}
/// Test lever: `thylacine.test-gpu-sever` has the create of a 61x53 surface lose
/// this compositor's transport to the broker, so its Gpu client latches failed
/// with no news from the broker. Nothing in the broker is armed.
#[cfg(feature = "test-mode")]
fn gpu_sever_declared() -> bool {
    bootarg_declared(b"thylacine.test-gpu-sever")
}
/// Test lever: `thylacine.test-episode-death` has this compositor die in the boot's first
/// trusted episode, a while after the seat went exclusive, so the trusted panel is up. It
/// panics, and may say nothing of it: the console is frozen for it until the episode ends, and
/// a line would keep it alive across that. The successor reads the same word at a later generation.
#[cfg(feature = "test-mode")]
fn test_die_in_episode(generation: u64, phase: u32) {
    const EXCLUSIVE: u32 = 2;
    if (generation, phase) == (1, EXCLUSIVE) && bootarg_declared(b"thylacine.test-episode-death") {
        let _ = libthyla_rs::time::sleep(core::time::Duration::from_millis(1500));
        panic!("thylacine.test-episode-death");
    }
}
/// Test lever: `thylacine.test-seat-start`, which halcyond also reads, refuses the
/// boot's first seat reservation, so the client's retry is reached on every run.
#[cfg(feature = "test-mode")]
pub(crate) fn test_refuse_first_reserve() -> bool {
    static REFUSED: core::sync::atomic::AtomicBool = core::sync::atomic::AtomicBool::new(false);
    bootarg_declared(b"thylacine.test-seat-start")
        && !REFUSED.swap(true, core::sync::atomic::Ordering::Relaxed)
}
#[cfg(feature = "test-mode")]
fn bootarg_declared(word: &[u8]) -> bool {
    // SAFETY: SVC wrappers over a path literal and an owned buffer.
    let fd = unsafe { t_open(T_WALK_OPEN_FROM_ROOT, b"/hw/chosen/bootargs".as_ptr(), 19, T_OREAD) };
    if fd < 0 {
        return false;
    }
    let mut buf = [0u8; 1024];
    let n = unsafe { t_read(fd, buf.as_mut_ptr(), buf.len()) };
    unsafe { t_close(fd) };
    // The broker's own rule for a word: it refuses an arming this one would ask for
    // on a line it reads otherwise.
    n > 0 && (n as usize) < buf.len() && lictor::gpu_api::bootarg_declared(&buf[..n as usize], word)
}

struct Tapestryd {
    comp: Comp,
    kbd: Option<InputDev>,
    /// The tablet function (G-7c; best-effort like the keyboard).
    tablet: Option<InputDev>,
    /// The relative-mouse function (best-effort like both): EV_REL
    /// deltas accumulate into the pointer position AND reach the focused
    /// surface as exact TEV_PTR_REL (mouse-look).
    mouse: Option<InputDev>,
    /// The tablet's axes as the device last gave each, and each one's
    /// inclusive max (ABS_INFO); scaled to display px at the SYN commit.
    tab: Tablet,
    tab_max: (u32, u32),
    mods: Mods,
}

/// A drain the broker does not answer is input that is gone, and nothing
/// else would say so: the compositor goes on without it. Said once.
fn unanswered(said: &mut bool, device: &str) {
    if !core::mem::replace(said, true) {
        say!("tapestryd: the broker did not answer the {}'s drain; its input is not read", device);
    }
}

impl Tapestryd {
    /// Deal with a reading of the seat -- asked on news, or the seat a
    /// drain's events are of -- before anything it covers is handed on.
    /// `false` when an episode is on: what was drained is no program's, and
    /// the pass starts again. A seat that has come back re-pends input and
    /// the GPU: neither queue was news while it was away.
    fn seat_read(&mut self, epoch: &mut SeatEpoch, seat: (u64, u32), pending: &mut u32) -> bool {
        match epoch.read(seat.0, seat.1) {
            Reading::Standing => {
                self.comp.interaction_on_seat(seat.0);
                true
            }
            Reading::Resumed => {
                self.comp.interaction_suspend();
                self.comp.interaction_on_seat(seat.0);
                self.mods.release();
                self.comp.seat_resumed();
                *pending |= news::INPUT | news::GPU;
                #[cfg(feature = "test-mode")]
                say!("tapestryd: seat back generation={}", seat.0);
                true
            }
            Reading::Episode => {
                #[cfg(feature = "test-mode")]
                test_die_in_episode(seat.0, seat.1);
                false
            }
        }
    }
}

impl Driver for Tapestryd {
    fn probe(res: &BoundResources) -> Result<Self, Error> {
        say!(
            "tapestryd: grant compat={} pci={:?} irq={} dma={:#x}",
            res.compatible,
            res.pci,
            res.irq.len(),
            res.dma_max
        );

        // The GPU function is mandatory.
        let g = gpu::Gpu::probe(
            GPU_BAR_WINDOW_VA,
            GPU_RING_VA,
            GPU_FLANE_VA,
            GPU_BLOB_PROBE_VA,
        )?;

        // The input functions are best-effort: an environment without them
        // (or without their functions in the gathered allowance) yields an
        // input-less compositor -- the scanout/present half is unaffected.
        // G-7c: BOTH virtio-input instances are probed identically (the
        // keyboard and the tablet share device id 18, reached as nth 0/1),
        // then classified by the EV_BITS config probe -- supports_abs() is
        // the tablet -- so QEMU device ordering never matters.
        let mut kbd: Option<InputDev> = None;
        let mut tablet: Option<InputDev> = None;
        let mut mouse: Option<InputDev> = None;
        let windows = [
            (0u32, KBD_BAR_WINDOW_VA, KBD_DMA_VA),
            (1u32, TAB_BAR_WINDOW_VA, TAB_DMA_VA),
            (2u32, MOUSE_BAR_WINDOW_VA, MOUSE_DMA_VA),
        ];
        for (nth, bar_va, dma_va) in windows {
            // Probe ALL instances unconditionally (G-7c audit F5): a
            // bring-up fault on one nth (FEATURES_OK, DMA, eventq size)
            // must not cost the other functions too -- a claim on an
            // ABSENT nth fails in microseconds, so there is nothing to
            // save by breaking early. probe() logs its own failure arm.
            // Classification is capability-driven (device ordering never
            // matters): EV_ABS = the tablet; EV_REL without ABS = the
            // mouse (the tablet also reports REL -- its wheel -- so the
            // ABS check runs first); neither = the keyboard.
            match InputDev::probe(nth, bar_va, dma_va) {
                Ok(dev) => {
                    if dev.supports_abs() {
                        if tablet.is_none() {
                            say!("tapestryd: input[{}] is the tablet", nth);
                            tablet = Some(dev);
                        }
                    } else if dev.supports_rel() {
                        if mouse.is_none() {
                            say!("tapestryd: input[{}] is the mouse", nth);
                            mouse = Some(dev);
                        }
                    } else if kbd.is_none() {
                        say!("tapestryd: input[{}] is the keyboard", nth);
                        kbd = Some(dev);
                    }
                }
                Err(_) => {}
            }
        }
        if kbd.is_none() && tablet.is_none() && mouse.is_none() {
            say!("tapestryd: no input functions (input-less)");
        }
        let tab_max = tablet
            .as_ref()
            .map(|t| (t.abs_max(ABS_X as u8), t.abs_max(ABS_Y as u8)))
            .unwrap_or((0x7FFF, 0x7FFF));

        Ok(Tapestryd {
            comp: Comp::new(g, declared_scale(), system_theme()),
            kbd,
            tablet,
            mouse,
            tab: Tablet::new(),
            tab_max,
            mods: Mods::default(),
        })
    }

    fn serve(mut self, _res: &BoundResources) -> Result<(), Error> {
        let listener = match post_srv_tapestry() {
            Ok(l) => l,
            Err(()) => {
                say!("tapestryd: /srv/tapestry post failed");
                return Err(Error::Hardware);
            }
        };
        let warp_listener = match post_srv_warp() {
            Ok(l) => l,
            Err(()) => {
                say!("tapestryd: /srv/warp post failed");
                return Err(Error::Hardware);
            }
        };

        // Armed before any bring-up GPU step, so two of its stall shots can
        // be aimed at bring-up (the compositor ctx create, a blit-convention
        // attempt) and the third at a composition health step.
        #[cfg(feature = "test-mode")]
        if latch_dead_declared() {
            if self.comp.gpu.test_arm_latch() {
                self.comp.test_latch_armed = true;
                say!("tapestryd: test-latch-dead armed (the engine stalls when a 97x89 surface retires, at the compositor ctx create, at one blit-convention attempt, at one health step once GPU composition runs, at a bind of the display's for a host 797 or 787 pixels high, and at the display's EDID for a host 1277 high)");
            } else {
                say!("tapestryd: test-latch-dead arm REFUSED by the broker");
            }
        }
        #[cfg(feature = "test-mode")]
        if latch_chained_declared() {
            if self.comp.gpu.test_arm_chained() {
                say!("tapestryd: test-latch-chained armed (the next two trusted takeovers each wait twice in series)");
            } else {
                say!("tapestryd: test-latch-chained arm REFUSED by the broker");
            }
        }
        #[cfg(feature = "test-mode")]
        if latch_restore_declared() {
            if self.comp.gpu.test_arm_restore() {
                say!("tapestryd: test-latch-restore armed (the next trusted episode's restore has its rebind of this compositor's frame refused)");
            } else {
                say!("tapestryd: test-latch-restore arm REFUSED by the broker");
            }
        }
        #[cfg(feature = "test-mode")]
        if gpu_sever_declared() {
            self.comp.test_sever_armed = true;
            say!("tapestryd: test-gpu-sever armed (a 61x53 surface's create loses the compositor's transport to the broker)");
        }

        // V-3b-1c-2a: prove the server host3d-ring path (venus-gated,
        // self-skipping) as bring-up evidence, before READY like the gpu probes.
        self.comp.warp_host3d_selftest();

        // V-3b-3c F1: prove a destroyed ring's ridx is re-mintable (the interim
        // monotonic-ridx could not reuse). Venus-gated + self-skipping like above.
        self.comp.warp_ring_recreate_selftest();

        // V-3b-3c-2: prove the device-memory (mem/<handle>) lifecycle -- alloc,
        // sentinel round-trip, destroy, handle-reuse. Venus-gated + self-skipping.
        self.comp.warp_mem_selftest();

        // vkQuake-arc W-3c-1 (WARP-WSI-DESIGN sections 4-6): the PRESENTABLE
        // lifecycle -- registration accept-set discrimination, the
        // `USE_MAPPABLE`-and-never-mapped HOST3D mint (4.1 as AMENDED: the
        // host refuses USE_SHAREABLE, and guest-invisibility is the absence
        // of any map, not the flag), the Direct bind, and the display-safe
        // teardown's ordering witness (destroy WHILE BOUND). Its arms assert.
        self.comp.warp_img_selftest();

        #[cfg(feature = "test-mode")]
        if bringup_death_declared() && !self.comp.gpu.venus_capset_blob.is_empty() {
            say!("tapestryd: test-bringup-death: ending before it serves, the device offers Vulkan");
            return Err(Error::Hardware);
        }

        self.comp.start_seat_coordinator()?;

        // READY last: all bring-up console output precedes it; the warden's
        // readiness pipe waits on exactly this line.
        let mut out = libthyla_rs::io::stdout();
        let _ = out.write_all(b"READY\n");
        self.comp.report_composed_posture();
        say!(
            "tapestryd: serving /srv/tapestry + /srv/warp ({}x{})",
            self.comp.gpu.width,
            self.comp.gpu.height
        );
        // build.sh's TEST_LEVERS verdict greps the built binary for this
        // line's text: present here, absent from a production build.
        #[cfg(feature = "test-mode")]
        say!("tapestryd: test levers compiled in (the test-mode feature; never in a production build)");
        let mut conns: Vec<Conn> = Vec::new();
        // Connections refused because the pool was full, and whether the warp
        // listener's budget being spent has been said since it last had room.
        let mut refused_conns: u32 = 0;
        let mut warp_budget_said = false;
        let mut warp_budget_spells: u32 = 0;
        let mut raw_events: Vec<RawInputEvent> = Vec::new();

        // The FRAME clock (section 18.4): a synthesized fixed-rate tick
        // riding the poll timeout (base virtio-gpu 2D has no guest vblank).
        // Re-anchored when the effective rate changes (the clock-rate ctl or
        // the idle throttle) and on unfreeze.
        let mut anchor = Instant::now();
        let mut ticks_done: u64 = 0;
        let mut cur_hz = self.comp.clock_hz;
        let mut was_frozen = false;
        // Residual-2 idle throttle: the last time real INPUT arrived. Init to
        // now so bring-up runs at the ctl rate until the console settles.
        let mut last_input = Instant::now();
        // I-6: a slow pass. Input reaches this loop as news, so a held pass
        // delays it and loses nothing (Lictor's input thread keeps the rings
        // drained). This names such a pass.
        #[cfg(feature = "test-mode")]
        let mut pass_mark = Instant::now();

        // Vote 147: Lictor says when one of its answers changed -- the seat,
        // an input queue, a fence list, the engine's state or the display's
        // counts (vote M37) -- and this loop asks only then. The watch is one
        // more descriptor in the poll below. Every reading of the seat, asked
        // alone on news or carried by a drain's reply, goes through the epoch
        // before anything it covers is handed on.
        let watch = match Watch::start(news::ALL) {
            Ok(w) => w,
            Err(error) => { say!("tapestryd: lictor news failed {:?}", error); return Err(error); }
        };
        // A pipe like the watch's: the reader of the Mac's layout has a thread of its own.
        let layouts = match lictor::follow::start(lictor::follow::bootargs(&mut [0; 1024])) {
            Ok(fd) => fd,
            Err(error) => { say!("tapestryd: the keymap's reader did not start: {}", error); return Err(Error::Hardware); }
        };
        // The trusted screen may still have the choice of a session that ended with a compositor before this one.
        if let Err(error) = self.comp.gpu.keymap("system") {
            say!("tapestryd: lictor did not take the machine's keymap: {:?}", error);
            return Err(error);
        }
        let mut layouts_told = false;
        let mut pending = 0u32;
        let mut epoch = SeatEpoch::new();
        // Per device: one device's unanswered drain is no word on another's.
        let mut unanswered_said = [false; 3];
        loop {
            pending |= watch.take();
            if watch.failed() {
                say!("tapestryd: lictor news failed");
                return Err(Error::Hardware);
            }
            // A latched client answers every call Err(Hardware) without asking
            // the broker, so no turn from here on could present, take a fence or
            // read the seat. Only SEAT news would otherwise find it, and the
            // broker has no reason to send any.
            if self.comp.gpu.client_failed() {
                say!("tapestryd: gpu client failed");
                return Err(Error::Hardware);
            }
            if pending & news::SEAT != 0 {
                pending &= !news::SEAT;
                let seat = match self.comp.gpu.seat_state() {
                    Ok(state) => state,
                    Err(error) => { say!("tapestryd: seat state failed {:?}", error); return Err(error); }
                };
                self.seat_read(&mut epoch, seat, &mut pending);
            }
            if epoch.away() {
                self.comp.interaction_suspend();
                // Nothing below runs until the seat returns, and its return is
                // news; whatever else arrives meanwhile stays pending.
                watch.wait();
                continue;
            }
            // Vote 50: told once and for good, and never while an episode is
            // on. The watch keeps the fact, so it is asked and not the bit.
            if watch.card_lost() {
                pending &= !news::CARD;
                self.comp.disks_are_gone();
            }
            let drain_input = pending & news::INPUT != 0;
            pending &= !news::INPUT;
            // The keyboard's events come with the seat they are of. With no
            // keyboard, no input news, or a drain the broker did not answer,
            // the seat stands as last read.
            if core::mem::take(&mut layouts_told) {
                let news = lictor::follow::news(layouts);
                if let Some(why) = news.refused { say!("tapestryd: keymap refused: {}", why); }
                if let Some(now) = news.in_force {
                    self.comp.keymap_is(&now, news.chosen);
                    self.mods.both = now.both;
                    self.mods.set_layout(now.layout);
                }
            }
            raw_events.clear();
            if drain_input {
                let read = self.kbd.as_mut().map(|kbd| kbd.drain(|ev| raw_events.push(ev)));
                if read == Some(None) {
                    unanswered(&mut unanswered_said[0], "keyboard");
                }
                if read.flatten().is_some_and(|seat| !self.seat_read(&mut epoch, seat, &mut pending)) {
                    continue;
                }
            }

            #[cfg(feature = "test-mode")]
            {
                let d = pass_mark.elapsed().as_millis() as u64;
                if d > SLOW_PASS_MS {
                    say!("tapestryd: serve pass took {} ms", d);
                }
                pass_mark = Instant::now();
            }
            // Residual-2: did any input device drain a raw event this pass?
            // Set after each of the three drains; bumps last_input.
            let mut input_seen = !raw_events.is_empty();
            // (1) Input drain -> keymap -> the Super chord layer (G-6c:
            // the compositor's reserved plane, intercepted ABOVE the
            // event stream -- a consumed key never reaches a surface) ->
            // the focused surface's events. Modifier keys always flow
            // (clients see mods; Mods::update identifies them).
            for ev in &raw_events {
                if ev.etype == EV_SYN && ev.code == pointer::SYN_DROPPED {
                    #[cfg(feature = "test-mode")]
                    say!("tapestryd: input reset (SYN_DROPPED)");
                    self.mods.release(); self.comp.seat_resumed(); continue;
                }
                if ev.etype == keymap::EV_LED && ev.code == keymap::LED_CAPSL {
                    self.mods.caps = ev.value != 0;
                }
                if ev.etype != EV_KEY {
                    continue; // EV_SYN separators etc.
                }
                let pressed = ev.value != 0;
                let was_mod = self.mods.update(ev.code, pressed);
                let mask = self.mods.mask();
                if !was_mod && self.comp.chord_key(ev.code, self.mods.chord(ev.code), ev.value, mask) {
                    if ev.value == 1 { self.mods.drop_accent(); }
                    continue;
                }
                let rune = if pressed {
                    self.mods.at(self.comp.keys_go_to());
                    self.mods.press(ev.code, ev.value == 2)
                } else {
                    0
                };
                self.comp.key_event(ev.code, ev.value, rune, mask);
            }

            // An event handled above can have waited out a whole trusted-path
            // episode inside a request the seat's owner parks until it ends
            // (a chord's reconcile, a retirement). What the pointer did
            // across an episode is no program's, and each pointer drain below
            // is answered with the seat its events are of: a seat that has
            // come back is dealt with before the first of them is handed on.
            //
            // (1b) Tablet drain (G-7c) -> the under-pointer surface. ABS
            // records update the raw position; the EV_SYN frame boundary
            // commits ONE coalesced MOVE (scaled to display px); BTN_*
            // and the wheel dispatch immediately (non-droppable). The
            // Super chord plane is a KEYBOARD reservation -- pointer
            // events flow regardless of held modifiers (clients see mods).
            if let Some(tab) = self.tablet.as_mut() {
                raw_events.clear();
                if drain_input {
                    let seat = tab.drain(|ev| raw_events.push(ev));
                    if seat.is_none() {
                        unanswered(&mut unanswered_said[1], "tablet");
                    }
                    if seat.is_some_and(|seat| !self.seat_read(&mut epoch, seat, &mut pending)) {
                        if input_seen {
                            last_input = Instant::now();
                        }
                        continue;
                    }
                }
                input_seen |= !raw_events.is_empty();
                let mask = self.mods.mask();
                let (dw, dh) = (self.comp.gpu.width, self.comp.gpu.height);
                let (mx, my) = self.tab_max;
                let comp = &mut self.comp;
                self.tab.read(raw_events.iter().map(|e| (e.etype, e.code, e.value)), |p| match p {
                    Ptr::At(ax, ay) => comp.ptr_move(pointer::place(ax, mx, dw), pointer::place(ay, my, dh), mask),
                    Ptr::Button(code, down) => comp.ptr_btn(code, down, mask),
                    Ptr::Scroll(delta) => comp.ptr_scroll(delta, mask),
                    Ptr::Dropped => {
                        #[cfg(feature = "test-mode")]
                        say!("tapestryd: pointer reset (SYN_DROPPED)");
                        comp.buttons_dropped();
                    }
                    Ptr::By(..) => {}
                });
            }
            // (1c) The mouse drain: REL_X/REL_Y deltas accumulate per SYN
            // frame then commit as ONE ptr_move_rel (exact deltas to the
            // focused surface + pointer accumulation); BTN_* and the
            // wheel dispatch immediately at the accumulated position
            // (same discipline as the tablet arm). REL values are signed
            // on the wire (i32 as u32).
            if let Some(m) = self.mouse.as_mut() {
                raw_events.clear();
                if drain_input {
                    let seat = m.drain(|ev| raw_events.push(ev));
                    if seat.is_none() {
                        unanswered(&mut unanswered_said[2], "mouse");
                    }
                    if seat.is_some_and(|seat| !self.seat_read(&mut epoch, seat, &mut pending)) {
                        if input_seen {
                            last_input = Instant::now();
                        }
                        continue;
                    }
                }
                input_seen |= !raw_events.is_empty();
                let mask = self.mods.mask();
                let comp = &mut self.comp;
                pointer::mouse(raw_events.iter().map(|e| (e.etype, e.code, e.value)), |p| match p {
                    Ptr::By(dx, dy) => comp.ptr_move_rel(dx, dy, mask),
                    Ptr::Button(code, down) => comp.ptr_btn(code, down, mask),
                    Ptr::Scroll(delta) => comp.ptr_scroll(delta, mask),
                    Ptr::Dropped => {
                        #[cfg(feature = "test-mode")]
                        say!("tapestryd: pointer reset (SYN_DROPPED)");
                        comp.buttons_dropped();
                    }
                    Ptr::At(..) => {}
                });
            }

            // (2) The FRAME tick (catch-up bounded to one tick per pass --
            // a stalled loop coalesces missed frames, honest for a
            // synthesized clock). Frozen under test-mode (section 18.6):
            // `tick` ctl writes drive time; the anchor re-seats on
            // unfreeze so no wall-clock backlog fires.
            let frozen = self.comp.test_frozen();
            // Residual-2 idle throttle: fold the input activity into last_input,
            // then pick the effective tick rate. Never throttle under test-mode
            // (the frozen clock is ctl-driven). `base_hz` is the ctl rate (60,
            // or whatever `tick`/clock ctl set); `eff_hz` drops to IDLE_HZ once
            // the console has been input-quiet for IDLE_AFTER_MS AND no visible
            // surface declared frame-intent DYNAMIC (reference/139 "Frame
            // intent") AND the present heuristic sees no sustained visible
            // animation. The DYNAMIC disjunct pins the ctl rate for a
            // continuous-animation client the present floor cannot detect (a
            // game presenting near ~8 Hz with a held key), while it is visible.
            if input_seen {
                last_input = Instant::now();
            }
            let base_hz = self.comp.clock_hz;
            let quiet_ms = last_input.elapsed().as_millis() as u64;
            // Probe the activity signals only on the idle path (preserving the
            // original short-circuit: not frozen, past the quiet threshold), so
            // test-mode's frozen clock is never perturbed and the O(surfaces)
            // visible-dynamic scan runs only when it can matter.
            let (animating, any_dyn) = if frozen || quiet_ms < IDLE_AFTER_MS {
                (false, false)
            } else {
                // Sequential (not a tuple literal): animating() borrows &mut,
                // any_visible_dynamic() borrows &self -- separate statements
                // keep the borrows non-overlapping.
                let a = self.comp.animating();
                let d = self.comp.any_visible_dynamic();
                (a, d)
            };
            let eff_hz = if frozen || quiet_ms < IDLE_AFTER_MS || animating || any_dyn {
                base_hz
            } else {
                IDLE_HZ.min(base_hz)
            };
            if eff_hz != cur_hz || (was_frozen && !frozen) {
                // Witness the transition: `dyn` distinguishes an intent pin
                // from an activity pin, and the flap the DYNAMIC pin removes
                // was previously unobservable (the felt-but-uncaught bug).
                // Test builds only: it fires on every input after a quiet
                // second, and a console renderer mirrors it into the
                // transcript the operator is typing into.
                #[cfg(feature = "test-mode")]
                if eff_hz != cur_hz {
                    say!(
                        "tapestryd: idle-throttle {} -> {} Hz (quiet_ms={} animating={} dyn={})",
                        cur_hz, eff_hz, quiet_ms, animating, any_dyn
                    );
                }
                cur_hz = eff_hz;
                anchor = Instant::now();
                ticks_done = 0;
            }
            was_frozen = frozen;
            let elapsed_ns = anchor.elapsed().as_nanos() as u64;
            if !frozen {
                let due = frame_clock::ticks_due(elapsed_ns, cur_hz);
                if due > ticks_done {
                    self.comp.ticks_coalesced += due - ticks_done - 1;
                    ticks_done = due;
                    self.comp.frame_tick();
                }
            }

            // (3) The fence pump (W2d): on GPU news, drain retired fenced
            // chains off the device and post each on its owning ctx; every
            // pass, the pumps they feed, then the deferred event-read +
            // fence-read deliveries (backward, remove-safe).
            let gpu_news = pending & news::GPU != 0;
            pending &= !news::GPU;
            self.comp.warp_service_fences(gpu_news);
            // The engine's state and the broker's count of display events are
            // those of its last reply of any kind; a change to either is GPU
            // news (vote M37), on which the fence pump's take has just asked.
            // Bind the screen if that is owed, then follow the host's display
            // if it changed and has stood.
            self.comp.bind_pump();
            // Then what a stall kept from the display, on the scanout just bound.
            self.comp.owed_pump();
            self.comp.display_pump();
            let mut i = conns.len();
            while i > 0 {
                i -= 1;
                let ok = conns[i].poll_events(&mut self.comp)
                    && conns[i].poll_fences(&mut self.comp)
                    && conns[i].poll_ring_fences(&mut self.comp);
                if !ok {
                    let mut c = conns.remove(i);
                    c.teardown(&mut self.comp);
                    // H-4b-2: once no conn of a real user principal that has
                    // acted is left (a login's mount alone has not), reap
                    // its empty layout scaffolding (occupied tiles are already
                    // gone via teardown's retire_conn). `conns` no longer holds
                    // `c`, so this scans only the survivors; reap_session_empties
                    // itself no-ops for the environment / system / unknown.
                    let gone_principal = c.peer_principal();
                    if !conns.iter().any(|o| o.holds_layout_of(gone_principal)) {
                        self.comp.reap_session_empties(gone_principal);
                    }
                    unsafe { t_close(c.raw_fd()) };
                }
            }
            // #210 custody mirror: fold every conn's park/parse posture
            // into Comp so the W_CTL reader (one conn) sees its siblings.
            #[cfg(feature = "test-mode")]
            {
                let (mut fp, mut rp, mut ib) = (0u32, 0u32, 0u32);
                let (mut fc, mut ff) = (0u32, 0u32);
                for c in &conns {
                    let (f, r, b, cx, fd) = c.w210_summary();
                    if f > 0 && fp == 0 {
                        fc = cx;
                        ff = fd;
                    }
                    fp += f as u32;
                    rp += r as u32;
                    if (b as u32) > ib {
                        ib = b as u32;
                    }
                }
                self.comp.w210_fparked = fp;
                self.comp.w210_rparked = rp;
                self.comp.w210_inbuf_max = ib;
                self.comp.w210_f_ctx = fc;
                self.comp.w210_f_fid = ff;
            }

            // (4) Poll: both listeners (while room; tapestry then warp,
            // Warp-2c) + every conn, bounded by the time to the next FRAME
            // tick. The conns Vec mixes both trees -- Conn.root disjoins
            // their qid spaces, everything else is shared machinery.
            // Per-root budgets (audit F7): a warp client can never close
            // the compositor's own door. Both listeners are still polled
            // together so `conn_base` stays 2 whenever either is armed;
            // each accept re-tests its own budget below.
            // ARM ONLY WHAT WE WILL ACCEPT FROM (round-2 F2 [P1]): a
            // pending connection keeps its listener permanently readable
            // (devsrv's backlog -> POLLIN), and t_poll returns instantly
            // when any fd is ready. Polling a listener whose accept the
            // budget will decline therefore spins the serve loop at 100%
            // -- in the console renderer, bypassing the whole idle
            // throttle. Each listener is armed iff its own accept can run.
            let warp_conns = conns.iter().filter(|c| c.root() == ROOT_WARP).count();
            // Both listeners stay armed when the pool is FULL: the accept
            // below then refuses the connect at once (accept + close), so
            // the backlog entry is consumed (no spin) and the caller sees
            // EOF immediately instead of blocking on the kernel handshake
            // deadline (5 s) inside its own loop -- the H-3b round R2-F2's
            // renderer stall. The warp arm still gates on ITS budget
            // (audit F7: it must never starve the tapestry listener).
            let arm_tapestry = true;
            let arm_warp = warp_conns < MAX_WARP_CONNS;
            // Unarmed, a warp connect waits on the kernel's handshake deadline
            // with nothing said here.
            if arm_warp {
                warp_budget_said = false;
            } else if !core::mem::replace(&mut warp_budget_said, true) {
                // A client can open and close a spell at will: said at powers
                // of two, like the refusals.
                warp_budget_spells = warp_budget_spells.wrapping_add(1);
                if warp_budget_spells.is_power_of_two() {
                    say!("tapestryd: warp connections at their budget ({}): a new warp connect waits (spell {})", MAX_WARP_CONNS, warp_budget_spells);
                }
            }
            let mut pollfds: Vec<TPollFd> = Vec::new();
            if arm_tapestry {
                pollfds.push(TPollFd {
                    fd: listener as i32,
                    events: T_POLLIN,
                    revents: 0,
                });
            }
            if arm_warp {
                pollfds.push(TPollFd {
                    fd: warp_listener as i32,
                    events: T_POLLIN,
                    revents: 0,
                });
            }
            self.comp.interaction_sweep();
            let conn_base = pollfds.len();
            for c in &conns {
                pollfds.push(TPollFd {
                    fd: c.raw_fd() as i32,
                    events: T_POLLIN,
                    revents: 0,
                });
            }
            let interaction_base = pollfds.len();
            self.comp.interaction_poll(&mut pollfds);
            // Last: interaction_ready finds its own by descriptor.
            pollfds.push(TPollFd {
                fd: watch.fd(),
                events: T_POLLIN,
                revents: 0,
            });
            pollfds.push(TPollFd { fd: layouts as i32, events: T_POLLIN, revents: 0 });
            let timeout = if frozen {
                30 // no tick scheduled; a short pace keeps input drained
            } else {
                // A fresh read: this pass's work (the tick itself, the fence
                // pump) must not push the next tick back.
                frame_clock::ms_until_tick(anchor.elapsed().as_nanos() as u64, cur_hz, ticks_done)
            };
            // A retired fenced chain arrives as GPU news: the GPU interrupt is
            // not pollable, so Lictor's loop keeps a 1 ms pace while chains are out.
            let rc = unsafe { t_poll(pollfds.as_mut_ptr(), pollfds.len(), timeout) };
            if rc >= 0 { self.comp.interaction_ready(&pollfds[interaction_base..]); }
            layouts_told = pollfds.last().is_some_and(|p| p.revents != 0);
            if rc < 0 {
                continue;
            }

            // (5) Service ready conns (backward, remove-safe), before the
            // accept: a conn that hung up gives its slot back first, so a
            // client that closes one connection and opens another is not
            // refused at a full pool for the slot it just left. The poll
            // results cover exactly the conns that stand here. A conn that
            // hung up goes this pass whatever its last bytes held (a partial
            // frame, a read that parks): both directions closed together, so
            // no request can follow and no reply be read.
            let nc = interaction_base - conn_base;
            let mut i = nc;
            while i > 0 {
                i -= 1;
                let re = pollfds[conn_base + i].revents;
                if re & (T_POLLIN | T_POLLHUP) != 0
                    && (!conns[i].service(&mut self.comp) || re & T_POLLHUP != 0)
                {
                    let mut c = conns.remove(i);
                    c.teardown(&mut self.comp);
                    // H-4b-2: once no conn of a real user principal that has
                    // acted is left (a login's mount alone has not), reap
                    // its empty layout scaffolding (occupied tiles are already
                    // gone via teardown's retire_conn). `conns` no longer holds
                    // `c`, so this scans only the survivors; reap_session_empties
                    // itself no-ops for the environment / system / unknown.
                    let gone_principal = c.peer_principal();
                    if !conns.iter().any(|o| o.holds_layout_of(gone_principal)) {
                        self.comp.reap_session_empties(gone_principal);
                    }
                    unsafe { t_close(c.raw_fd()) };
                }
            }

            // (6) Accept (one per listener per pass).
            // Accept from each ARMED listener. The arming above already
            // encodes both budgets, and `conn_base` is derived from how
            // many were pushed -- never a hardcoded 2 (round-2 F2). The
            // tapestry accept runs first and may fill the last slot, so
            // the warp arm re-tests (round-1 F9's overshoot guard, kept).
            let mut idx = 0usize;
            if arm_tapestry {
                if pollfds[idx].revents & T_POLLIN != 0 {
                    let h = unsafe { t_srv_accept(listener) };
                    if h >= 0 {
                        if conns.len() < MAX_CONNS {
                            if let Some(id) = self.comp.next_conn_id() {
                                conns.push(Conn::new(h, id, ROOT_TAPESTRY));
                            } else { unsafe { t_close(h) }; }
                        } else {
                            // Refuse fast: the pool is full.
                            unsafe { t_close(h) };
                            refused_conns = refused_conns.wrapping_add(1);
                            if refused_conns.is_power_of_two() {
                                let warp_now = conns.iter().filter(|c| c.root() == ROOT_WARP).count();
                                say!("tapestryd: tapestry connect refused -- the pool is full ({} of {}, {} warp; {} refused so far)", conns.len(), MAX_CONNS, warp_now, refused_conns);
                            }
                        }
                    }
                }
                idx += 1;
            }
            if arm_warp && pollfds[idx].revents & T_POLLIN != 0 {
                let h = unsafe { t_srv_accept(warp_listener) };
                if h >= 0 {
                    if conns.len() < MAX_CONNS {
                        if let Some(id) = self.comp.next_conn_id() {
                            conns.push(Conn::new(h, id, ROOT_WARP));
                        } else { unsafe { t_close(h) }; }
                    } else {
                        unsafe { t_close(h) };
                        refused_conns = refused_conns.wrapping_add(1);
                        if refused_conns.is_power_of_two() {
                            let warp_now = conns.iter().filter(|c| c.root() == ROOT_WARP).count();
                            say!("tapestryd: warp connect refused -- the pool is full ({} of {}, {} warp; {} refused so far)", conns.len(), MAX_CONNS, warp_now, refused_conns);
                        }
                    }
                }
            }
        }
    }
}

#[no_mangle]
pub extern "C" fn rs_main() -> i64 {
    libthyla_rs::last_words::withhold();
    run::<Tapestryd>()
}

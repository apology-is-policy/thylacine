// /bin/tapestry-demo -- the first tapestryd client (Tapestry G-3; the
// section 18.9 gate: "tapestry-demo plasma LIVE via screendump"). Draws the
// P4-L 4-quadrant pattern (the tools/screendump.sh -v contract: quadrant
// centers exact) as a static background, with an animated XOR plasma block
// in the display center -- geometrically clear of the four -v sample points
// (the block spans (3w/8, 3h/8)..(5w/8, 5h/8); the samples sit at (w/4, h/4)
// etc.), so -v is animation-phase-independent while any two dumps a frame
// apart differ inside the block: the liveness witness.
//
// This binary IS the end-to-end proof of the whole G-2/G-3 path: a private
// /srv/tapestry session -> surface mint -> create -> the weave map
// (SYS_WEFT_MAP -> the kernel's Tweft -> tapestryd's share -> the
// cross-Proc zero-copy mapping -- the G-2-audit F2 round-trip E2E residue,
// discharged here) -> Loom presents (the CQE recycle gate) -> the FRAME
// event clock pacing the animation. joey spawns it post-pivot and leaves it
// running (the presented surface must outlive the probe ladder for the
// per-boot pattern gate).

#![no_std]
#![no_main]

extern crate alloc;

#[global_allocator]
static GLOBAL_ALLOCATOR: libthyla_rs::alloc::ThylaAlloc = libthyla_rs::alloc::ThylaAlloc;

use libthyla_rs::time::{sleep, Duration};
use tapestry::{
    Event, FrameIntent, Rect, Surface, TapError, COMPOSITOR_RETURN_MS, TEV_CLOSE, TEV_FRAME,
    TEV_KEY,
};

macro_rules! say {
    ($($a:tt)*) => {{
        let mut s = alloc::format!($($a)*);
        s.push('\n');
        let _ = libthyla_rs::t_putstr(&s);
    }};
}

const COLOR_RED: u32 = 0xFFFF_0000;
const COLOR_GREEN: u32 = 0xFF00_FF00;
const COLOR_BLUE: u32 = 0xFF00_00FF;
const COLOR_WHITE: u32 = 0xFFFF_FFFF;

const CONNECT_TRIES: u32 = 25;
const CONNECT_DELAY_MS: u64 = 200;

// A present refused while the compositor's GPU engine is stalled behind another
// client's work is a dropped frame; past the engine's abandonment bound (30 s)
// it is dead and the refusal stands.
const PRESENT_RETRY_MS: u64 = 31_000;
const PRESENT_RETRY_DELAY_MS: u64 = 100;

fn draw_quadrants(px: &mut [u32], w: u32, h: u32) {
    let (hw, hh) = (w / 2, h / 2);
    for y in 0..h {
        for x in 0..w {
            let c = match (x < hw, y < hh) {
                (true, true) => COLOR_RED,
                (false, true) => COLOR_GREEN,
                (true, false) => COLOR_BLUE,
                (false, false) => COLOR_WHITE,
            };
            px[(y * w + x) as usize] = c;
        }
    }
}

/// The animated XOR plasma (pure-integer, the aux-POC renderer) into the
/// center block only.
fn draw_plasma(px: &mut [u32], w: u32, bx: u32, by: u32, bw: u32, bh: u32, phase: u32) {
    for y in 0..bh {
        for x in 0..bw {
            let v = ((x ^ y).wrapping_add(phase)) as u8;
            let r = v as u32;
            let g = v.wrapping_mul(3) as u32;
            let b = v.wrapping_mul(7) as u32;
            px[((by + y) * w + (bx + x)) as usize] = 0xFF00_0000 | (r << 16) | (g << 8) | b;
        }
    }
}

#[no_mangle]
pub extern "C" fn rs_main() -> i64 {
    // Bounded connect retry: tapestryd is warden-spawned long before this
    // post-pivot demo, but a slow bring-up must not flake the boot.
    let mut surf: Option<Surface> = None;
    // "small": a surface whose three frames lie in one piece of memory, as those of no larger one do.
    let small = libthyla_rs::env::args().any(|a| a == b"small");
    for i in 0..CONNECT_TRIES {
        match if small { Surface::open(400, 300) } else { Surface::fullscreen() } {
            Ok(s) => {
                surf = Some(s);
                break;
            }
            Err(e) => {
                if i == CONNECT_TRIES - 1 {
                    say!("tapestry-demo: FAIL connect/create {:?}", e);
                    return 1;
                }
                let _ = sleep(Duration::from_millis(CONNECT_DELAY_MS));
            }
        }
    }

    // reference/139 "Frame intent" regression lever (the throttle gate): argv
    // declares this surface's intent, and "idle" makes it present ONCE then
    // stop -- a visible surface whose animating() falls to false, so only the
    // DYNAMIC pin can hold the compositor clock. No args = the plain demo
    // (unchanged). Scanned across all args so argv[0] cannot match a token.
    let mut intent: Option<FrameIntent> = None;
    let mut idle_mode = false;
    for a in libthyla_rs::env::args() {
        match core::str::from_utf8(a) {
            Ok("static") => intent = Some(FrameIntent::Static),
            Ok("dynamic") => intent = Some(FrameIntent::Dynamic),
            Ok("idle") => idle_mode = true,
            _ => {}
        }
    }

    // One pass per compositor. On `Gone` (COMPOSITOR-SUPERVISION 6) the pass
    // ends, which drops the surface and its mapping before the kernel reaps
    // them, and the next pass re-attaches to the compositor that comes back.
    let mut next = surf;
    loop {
        let mut surf = match next.take() {
            Some(s) => s,
            None => match Surface::fullscreen_within(COMPOSITOR_RETURN_MS) {
                Ok(s) => {
                    say!("tapestry-demo: re-attached");
                    s
                }
                Err(e) => {
                    say!("tapestry-demo: FAIL no compositor came back {:?}", e);
                    return 1;
                }
            },
        };
        match demo(&mut surf, intent, idle_mode) {
            Ok(code) => return code,
            Err(Gone) => say!("tapestry-demo: compositor gone; re-attaching"),
        }
    }
}

/// The compositor went away under a pass (`TapError::Gone`).
struct Gone;

/// Draw and animate on one surface until the demo ends (`Ok`, its exit code)
/// or the compositor goes (`Err`).
fn demo(surf: &mut Surface, intent: Option<FrameIntent>, idle_mode: bool) -> Result<i64, Gone> {
    let (w, h) = (surf.w, surf.h);
    if let Some(i) = intent {
        let _ = surf.intent(i);
    }
    // TAPESTRY 18.4: the plasma animates per FRAME, so arm the clock. The
    // idle lever stays unarmed: it never paces, and its intent leg then
    // shows that intent pins the RATE without arming delivery.
    if !idle_mode {
        match surf.frame(true) {
            Ok(()) => {}
            Err(TapError::Gone) => return Err(Gone),
            Err(e) => {
                say!("tapestry-demo: FAIL frame on {:?}", e);
                return Ok(1);
            }
        }
    }

    // The plasma block: display-center, clear of the -v quadrant sample
    // points by construction (samples at (w/4,h/4),(3w/4,h/4),(w/4,3h/4),
    // (3w/4,3h/4); the block spans (3w/8..5w/8, 3h/8..5h/8)).
    let (bx, by, bw, bh) = (3 * w / 8, 3 * h / 8, w / 4, h / 4);
    if bx <= w / 4 || bx + bw >= 3 * w / 4 || by <= h / 4 || by + bh >= 3 * h / 4 {
        say!("tapestry-demo: FAIL degenerate geometry {}x{}", w, h);
        return Ok(1);
    }

    // Frame 0: the full quadrant background + the first plasma phase.
    {
        let px = surf.pixels();
        draw_quadrants(px, w, h);
        draw_plasma(px, w, bx, by, bw, bh, 0);
    }
    let first = libthyla_rs::time::Instant::now();
    while let Err(e) = surf.present(None) {
        if matches!(e, TapError::Gone) {
            return Err(Gone);
        }
        if first.elapsed().as_millis() as u64 >= PRESENT_RETRY_MS {
            say!("tapestry-demo: FAIL first present {:?}", e);
            return Ok(1);
        }
        let _ = sleep(Duration::from_millis(PRESENT_RETRY_DELAY_MS));
    }
    say!("tapestry-demo: surface {} up {}x{} (plasma {}x{}@{},{})", surf.id, w, h, bw, bh, bx, by);

    // The animation loop: FRAME-paced partial presents of the plasma block.
    // Each present rotates slots, so every slot's plasma region is redrawn
    // on its turn (the quadrant background lives in the resource from frame
    // 0 -- partial rects never touch it).
    let mut phase: u32 = 0;
    let mut frames: u64 = 0;
    let mut refused_since: Option<libthyla_rs::time::Instant> = None;
    loop {
        let ev: Event = match surf.wait_event() {
            Ok(ev) => ev,
            Err(TapError::Gone) => return Err(Gone),
            Err(e) => {
                say!("tapestry-demo: event stream ended {:?}", e);
                return Ok(1);
            }
        };
        match ev.kind {
            TEV_FRAME => {
                if idle_mode {
                    // Present-once-idle: the frame-0 present already took the
                    // scanout; stay visible but stop presenting so animating()
                    // falls to false and the intent pin becomes the only signal.
                    continue;
                }
                phase = phase.wrapping_add(3);
                // GPU-DESIGN 4.5.8b. Frame 0 painted the quadrant background
                // into SLOT 0 only; every frame after draws just the plasma
                // box into a ROTATING slot. So a slot on its first use (age 0)
                // has never held the background at all -- it holds the
                // alloc-time zeros -- and presenting only the box would leave
                // black around it. This is invisible while one host resource
                // per generation accumulates the frames; per-slot resources
                // (C-2d-b) remove that, so the background is repainted per
                // slot. Steady state is unchanged: the damage rect is constant,
                // so at age >= 1 there is nothing extra to repaint.
                let fresh = surf.age() == 0;
                {
                    let px = surf.pixels();
                    if fresh {
                        draw_quadrants(px, w, h);
                    }
                    draw_plasma(px, w, bx, by, bw, bh, phase);
                }
                let damage = if fresh {
                    None
                } else {
                    Some(Rect { x: bx, y: by, w: bw, h: bh })
                };
                if let Err(e) = surf.present(damage) {
                    if matches!(e, TapError::Gone) {
                        return Err(Gone);
                    }
                    let since = *refused_since.get_or_insert_with(libthyla_rs::time::Instant::now);
                    if since.elapsed().as_millis() as u64 >= PRESENT_RETRY_MS {
                        say!("tapestry-demo: FAIL present {:?}", e);
                        return Ok(1);
                    }
                    continue;
                }
                refused_since = None;
                frames += 1;
                if frames == 60 {
                    say!("tapestry-demo: 60 frames woven");
                }
            }
            TEV_KEY => {
                say!(
                    "tapestry-demo: key code={} value={} rune={:#x} mods={:#x}",
                    ev.code,
                    ev.value,
                    ev.rune,
                    ev.mods
                );
            }
            TEV_CLOSE => {
                say!("tapestry-demo: CLOSE received; exiting");
                return Ok(0);
            }
            _ => {}
        }
    }
}

// gallery <image> -- the fullscreen inline-media viewer (I-47, the `view
// --fullscreen` variant, HALCYON.md 14.7). Has a recognized image decoded by
// `view-decode`, as `view` does -- a process that can reach nothing but the picture
// (BROWSER-IPC-DESIGN 10.1) -- and blits it letterboxed to a fullscreen tapestryd surface
// (the DOSBox/Quake client pattern; rides I-40/I-45, no new compositor code). Esc or
// q exits. Unlike `view`, a non-image is an error -- a fullscreen `cat` is
// meaningless, so there is no fallback.

#![no_std]
#![no_main]

extern crate alloc;

use alloc::string::String;
use alloc::vec::Vec;

#[global_allocator]
static GLOBAL_ALLOCATOR: libthyla_rs::alloc::ThylaAlloc = libthyla_rs::alloc::ThylaAlloc;

use libthyla_rs::env;
use libthyla_rs::eprintln;
use libthyla_rs::fs::File;
use libthyla_rs::io;
use libthyla_rs::time::{sleep, Duration};

use tapestry::window::{Turn, Window};
use tapestry::{FrameIntent, Surface, TapError, COMPOSITOR_RETURN_MS, TEV_CLOSE, TEV_KEY};
use view::confined::decode;
use view::{sniff, Kind, Raster, NOT_A_PICTURE, READ_CAP};

macro_rules! say {
    ($($a:tt)*) => {{
        let mut s = alloc::format!($($a)*);
        s.push('\n');
        let _ = libthyla_rs::t_putstr(&s);
    }};
}

// The most pixels gallery shows, checked from the headers before the decode, so an image
// past it is a clean error. What the decoder may draw for it is `view::decoder_pages`:
// 432 MiB for the worst, a malformed 16-bit PNG (view's lib.rs derives the figures).
// gallery itself holds the raster, 48 MiB at most.
const GALLERY_MAX_PIXELS: u64 = 12 * 1024 * 1024;

// tapestryd is warden-spawned well before this, but a slow bring-up must not
// flake a manual/menu run.
const CONNECT_TRIES: u32 = 25;
const CONNECT_DELAY_MS: u64 = 200;

// A present refused while the compositor's GPU engine is stalled behind another
// client's work goes through once the engine revives; past the engine's
// abandonment bound (30 s) it is dead and the refusal stands.
const PRESENT_RETRY_MS: u64 = 31_000;
const PRESENT_RETRY_DELAY_MS: u64 = 100;

/// Paint the whole surface and present it. Every present paints the FULL buffer, so the multi-slot
/// rotation caveat (GPU-DESIGN 4.5.8b) never applies: no partial rect relies on stale slot content.
fn repaint(surf: &mut Surface, raster: &Raster) -> Result<gallery::Fit, TapError> {
    let (w, h) = (surf.w, surf.h);
    let fit = gallery::paint(surf.pixels(), w, h, &raster.argb, raster.w, raster.h);
    present_retrying(surf).map(|()| fit)
}

fn present_retrying(surf: &mut Surface) -> Result<(), TapError> {
    let start = libthyla_rs::time::Instant::now();
    loop {
        match surf.present(None) {
            Ok(()) => return Ok(()),
            Err(TapError::Gone) => return Err(TapError::Gone),
            Err(e) if start.elapsed().as_millis() as u64 >= PRESENT_RETRY_MS => return Err(e),
            Err(_) => {
                let _ = sleep(Duration::from_millis(PRESENT_RETRY_DELAY_MS));
            }
        }
    }
}

/// A name as it may be said on a terminal: a control character is a `?`.
fn printable(name: &str) -> String {
    name.chars().map(|c| if c.is_control() { '?' } else { c }).collect()
}

#[no_mangle]
pub extern "C" fn rs_main() -> i64 {
    let path = match env::args().operands().next() {
        Some(p) => match core::str::from_utf8(p) {
            Ok(s) => s,
            Err(_) => {
                eprintln!("gallery: non-UTF-8 path");
                return 2;
            }
        },
        None => {
            eprintln!("usage: gallery <image>");
            return 2;
        }
    };

    let mut f = match File::open(path) {
        Ok(f) => f,
        Err(e) => {
            eprintln!("gallery: {}: {:?}", printable(path), e);
            return 1;
        }
    };
    let bytes: Vec<u8> = match io::slurp_capped(&mut f, READ_CAP) {
        Ok(b) => b,
        Err(e) => {
            eprintln!("gallery: {}: read failed: {:?}", printable(path), e);
            return 1;
        }
    };

    // Unlike view, a non-image is an error -- there is no fullscreen fallback.
    if sniff(&bytes) == Kind::Other {
        eprintln!("gallery: {}: {}", printable(path), NOT_A_PICTURE);
        return 1;
    }
    let raster = match decode(bytes, GALLERY_MAX_PIXELS) {
        Ok(r) => r,
        Err(why) => {
            eprintln!("gallery: {}: {}", printable(path), why);
            return 1;
        }
    };

    // Connect a fullscreen tapestryd window (bounded retry, the tapestry-demo
    // pattern). The loop YIELDS the Window directly, so there is no post-loop
    // `unwrap` whose soundness would silently depend on CONNECT_TRIES being
    // non-zero (F3).
    let window = 'connect: {
        for i in 0..CONNECT_TRIES {
            match Window::fullscreen() {
                Ok(s) => break 'connect s,
                Err(e) => {
                    if i + 1 == CONNECT_TRIES {
                        eprintln!("gallery: no compositor: {:?}", e);
                        return 1;
                    }
                    let _ = sleep(Duration::from_millis(CONNECT_DELAY_MS));
                }
            }
        }
        // Reachable only if CONNECT_TRIES were 0 (the loop never runs); a clean
        // exit rather than a panic.
        eprintln!("gallery: no compositor (no connect attempts)");
        return 1;
    };
    let title = alloc::format!("title Gallery · {}", path);
    // One pass per compositor. On `Gone` (COMPOSITOR-SUPERVISION 6) the pass
    // ends, which drops the window and its mapping before the kernel reaps
    // them, and the next pass re-attaches to the compositor that comes back.
    let mut next = Some(window);
    loop {
        let mut window = match next.take() {
            Some(w) => w,
            None => match Window::fullscreen_within(COMPOSITOR_RETURN_MS) {
                Ok(w) => w,
                Err(e) => {
                    eprintln!("gallery: no compositor came back: {:?}", e);
                    return 1;
                }
            },
        };
        match show(&mut window, path, &title, &raster) {
            Ok(code) => return code,
            Err(Gone) => eprintln!("gallery: compositor gone; re-attaching"),
        }
    }
}

/// The compositor went away under a pass (`TapError::Gone`).
struct Gone;

/// Name, paint and serve one window until the viewer exits (`Ok`, its exit
/// code) or the compositor goes (`Err`).
fn show(window: &mut Window, path: &str, title: &str, raster: &Raster) -> Result<i64, Gone> {
    let surf = window.surface();
    let mut said = false;
    match surf.surface_ctl(title) {
        Ok(()) => {}
        Err(TapError::Gone) => return Err(Gone),
        Err(e) => {
            eprintln!("gallery: could not name its pane: {:?}", e);
            return Ok(1);
        }
    }
    // A still image: declare Static so the compositor does not pace us a frame
    // clock (we present once, and again only when the window says so).
    let _ = surf.intent(FrameIntent::Static);

    loop {
        match window.turn() {
            Ok(Turn::Event(ev)) => match ev.kind {
                TEV_KEY if gallery::is_exit_key(ev.code, ev.value, ev.rune) => return Ok(0),
                TEV_CLOSE => return Ok(0),
                _ => {}
            },
            Ok(Turn::Paint) => match repaint(window.surface(), raster) {
                Ok(fit) if !said => {
                    said = true;
                    let (w, h) = (window.surface().w, window.surface().h);
                    say!(
                        "gallery: {} {}x{} shown {}x{} at {},{} on {}x{}",
                        path, raster.w, raster.h, fit.fw, fit.fh, fit.ox, fit.oy, w, h
                    );
                }
                Ok(_) => {}
                Err(TapError::Gone) => return Err(Gone),
                Err(e) => {
                    eprintln!("gallery: present failed: {:?}", e);
                    return Ok(1);
                }
            },
            Ok(Turn::Dark(TapError::NoRoom)) => {
                eprintln!("gallery: no memory for its display; it is shown when memory is free")
            }
            Ok(Turn::Dark(e)) => {
                eprintln!("gallery: its display is unavailable ({:?}); switch away and back to retry", e)
            }
            Err(TapError::Gone) => return Err(Gone),
            Err(e) => {
                eprintln!("gallery: its window ended: {:?}", e);
                return Ok(1);
            }
        }
    }
}

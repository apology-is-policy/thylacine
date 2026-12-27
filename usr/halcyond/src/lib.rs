// halcyond (lib) -- the brain (HALCYON.md section 13.1): everything that
// thinks, and nothing that syscalls. Pure logic over injected bytes, so
// every module here is host-testable; the bin half (main.rs, the `guest`
// feature) owns the Surface, the console, and the event loop.
//
// H-2c landed the rasterization floor: the vendored IBM Plex Sans faces (the
// DejaVu -> Public Sans -> IBM Plex Sans supersessions closed 2026-09-07) + a
// glyph source that fills a cartoon atlas on demand -- since HALCYON-TYPE
// TY-1 through the outline path (`outline`: skrifa + zeno, the smoothing
// stroke) rather than fontdue. The transcript model, layout, theme, and
// Beacon parsing arrived at H-2d.

#![no_std]

extern crate alloc;

#[cfg(test)]
extern crate std;

/// The tests' heap, which refuses a thread its large blocks when a test asks for that, and counts
/// what a thread holds of it.
#[cfg(test)]
mod short {
    use core::cell::Cell;
    use std::alloc::{GlobalAlloc, Layout, System};

    const LARGE: usize = 64 << 10;
    std::thread_local! {
        static LEFT: Cell<usize> = const { Cell::new(usize::MAX) };
        // What this thread holds, and the most it has held.
        static HELD: Cell<(isize, isize)> = const { Cell::new((0, 0)) };
        static SPARE: Cell<bool> = const { Cell::new(true) };
    }

    /// What a block of `size` takes of a guest's heap (`thyla_heap`): dlmalloc's chunk of it, or whole pages.
    fn takes(size: usize) -> isize {
        let n = if size < 256 << 10 { (size + 8).next_multiple_of(16).max(32) } else { size.next_multiple_of(4096) };
        n as isize
    }

    fn held(more: isize) {
        // A thread that ends frees its last blocks after its counts have gone.
        let _ = HELD.try_with(|h| {
            let now = h.get().0 + more;
            h.set((now, h.get().1.max(now)));
        });
    }

    fn had(size: usize) -> bool {
        size < LARGE
            || LEFT.with(|left| match left.get() {
                usize::MAX => true,
                0 => false,
                n => {
                    left.set(n - 1);
                    true
                }
            })
    }

    struct Heap;
    // SAFETY: the system's own blocks, or none.
    unsafe impl GlobalAlloc for Heap {
        unsafe fn alloc(&self, l: Layout) -> *mut u8 {
            if !had(l.size()) {
                return core::ptr::null_mut();
            }
            held(takes(l.size()));
            unsafe { System.alloc(l) }
        }
        unsafe fn dealloc(&self, p: *mut u8, l: Layout) {
            held(-takes(l.size()));
            unsafe { System.dealloc(p, l) }
        }
        unsafe fn realloc(&self, p: *mut u8, l: Layout, size: usize) -> *mut u8 {
            if !had(size) {
                return core::ptr::null_mut();
            }
            // Both blocks are held while one is copied into the other.
            held(takes(size));
            held(-takes(l.size()));
            unsafe { System.realloc(p, l, size) }
        }
    }

    #[global_allocator]
    static HEAP: Heap = Heap;

    /// What `f` gives, the most this thread held in it above what it held before, and what it holds after.
    pub fn peak<R>(f: impl FnOnce() -> R) -> (R, isize, isize) {
        let before = HELD.with(|h| h.get().0);
        HELD.with(|h| h.set((before, before)));
        let r = f();
        let (after, most) = HELD.with(|h| h.get());
        (r, most - before, after - before)
    }

    /// Whether this thread has memory for what can be done without.
    pub fn has_spare() -> bool {
        SPARE.with(|s| s.get())
    }

    /// What `f` gives when it has none.
    pub fn without_spare<R>(f: impl FnOnce() -> R) -> R {
        SPARE.with(|s| s.set(false));
        let r = f();
        SPARE.with(|s| s.set(true));
        r
    }

    /// What `f` gives when this thread is refused every large block after `n`.
    pub fn after<R>(n: usize, f: impl FnOnce() -> R) -> R {
        LEFT.with(|left| left.set(n));
        let r = f();
        LEFT.with(|left| left.set(usize::MAX));
        r
    }
}

pub mod apprecord;
pub mod application;
pub mod ballast;
pub mod chrome;
pub mod clipboard;
pub mod clipbroker;
pub mod controllers;
pub mod interaction;
pub mod hostbindings;
pub mod downq;
pub mod grid;
pub mod help;
pub mod indicator;
pub mod inlineaccum;
pub mod inlinecache;
pub mod input;
#[cfg(any(test, feature = "test-mode"))]
pub mod latency;
pub mod layout;
pub mod menu;
pub mod modeview;
pub mod picker;
pub mod dialog;
pub mod outline;
pub mod rail;
pub mod rebinds;
pub mod relayout;
pub mod relink;
pub mod paneroute;
pub mod raster;
pub mod select;
pub mod session_init;
pub mod spare;
pub mod servicewire;
pub mod servicepool;
pub mod status;
pub mod tile;
pub mod tiles;
pub mod transcript;
pub mod viewtest;

/// Whether a user of this name can have a service `halcyon-<name>`: what corvus lets a new user be
/// called, which is one component of a path and has room behind `halcyon-` (docs/FIRST-START.md 3).
pub fn user_ok(name: &str) -> bool {
    (1..=24).contains(&name.len())
        && name
            .bytes()
            .all(|b| b.is_ascii_alphanumeric() || b"._-".contains(&b))
        && !matches!(name, "." | "..")
}

#[cfg(test)]
mod user_tests {
    use super::user_ok;
    use corvus::founding::user_name_ok;

    #[test]
    fn whoever_corvus_makes_has_a_session_service() {
        for a in 0..128u8 {
            for b in 0..128u8 {
                let two = [a, b];
                let name = core::str::from_utf8(&two).unwrap();
                assert_eq!(user_ok(name), user_name_ok(&two), "{name:?}");
                assert_eq!(user_ok(&name[..1]), user_name_ok(&two[..1]), "{a}");
            }
        }
        for n in [0, 23, 24, 25, 32] {
            let name = "a".repeat(n);
            assert_eq!(user_ok(&name), user_name_ok(name.as_bytes()), "{n}");
        }
    }
}

/// The vendored proportional faces (third_party/ibm-plex; HALCYON-VISUAL.md
/// section 7 + HALCYON.md section 4 -- IBM Plex Sans, operator-ratified
/// 2026-09-07, superseding Public Sans which had superseded DejaVu Sans
/// Condensed). The LEGACY profile's weight rule (the operator's): baseline
/// body/chrome is Text (450); bigger type (headings) is Regular (400),
/// italic in full (section 8.1). So TEXT is the baseline upright,
/// TEXT_ITALIC carries em--emph (baseline-size inline italic), BOLD is the
/// one bold (em--strong), and HEADING_ITALIC is the Regular-weight (400)
/// italic headings use. Cornucopia (raster) owns preformatted/terminal
/// content; nothing here does.
pub const IBM_PLEX_SANS_TEXT: &[u8] =
    include_bytes!("../../../third_party/ibm-plex/ttf/IBMPlexSans-Text.ttf");
pub const IBM_PLEX_SANS_TEXT_ITALIC: &[u8] =
    include_bytes!("../../../third_party/ibm-plex/ttf/IBMPlexSans-TextItalic.ttf");
pub const IBM_PLEX_SANS_BOLD: &[u8] =
    include_bytes!("../../../third_party/ibm-plex/ttf/IBMPlexSans-Bold.ttf");
pub const IBM_PLEX_SANS_HEADING_ITALIC: &[u8] =
    include_bytes!("../../../third_party/ibm-plex/ttf/IBMPlexSans-Italic.ttf");
/// The INSTRUMENT profile's three (HALCYON-INSTRUMENT 7.1, ruling 6): the
/// mockup's Plex Sans 400 body / rails / buttons, 500 header names /
/// headings / strong chrome, 600 brand -- roman headings, the emphasis
/// italic being HEADING_ITALIC above (the 400 italic). Faces are profile
/// assets, never theme keys; the legacy four stay for the legacy profile.
/// +~600 KB in the binary, accepted (7.1): the faces are identity.
pub const IBM_PLEX_SANS_REGULAR: &[u8] =
    include_bytes!("../../../third_party/ibm-plex/ttf/IBMPlexSans-Regular.ttf");
pub const IBM_PLEX_SANS_MEDIUM: &[u8] =
    include_bytes!("../../../third_party/ibm-plex/ttf/IBMPlexSans-Medium.ttf");
pub const IBM_PLEX_SANS_SEMIBOLD: &[u8] =
    include_bytes!("../../../third_party/ibm-plex/ttf/IBMPlexSans-SemiBold.ttf");

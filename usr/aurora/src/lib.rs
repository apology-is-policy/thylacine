// aurora (lib) -- the renderer's pure half: the cell painter (`render`), the
// F10 settings panel's state machine and drawing (`osd`), and the config
// file's grammar (`config`). None of it takes a syscall except the config
// file's load and save, which the `backend` feature gates; the bin half
// (main.rs) owns the console drain/feed pair, the tapestry surface and the
// loop.
//
// The split exists for the tests. aurora was a bin-only `no_std` crate, so
// `cargo test` could not build it for any host, and the nine unit tests these
// modules carried were written "DORMANT" -- pinned contracts that nothing ran.
// With the bin's dependencies behind `backend`, `--no-default-features` builds
// the three modules for the host and `tools/test-rust.sh` runs them.

#![no_std]

extern crate alloc;

pub mod config;
pub mod osd;
pub mod render;

/// AURORA.md 3: follow the console program's synchronized frame (DEC mode
/// 2026) for one pass. Aurora captures no VT events, so it reads the VT's
/// state: a change in `frames`, the count of frames opened, is a new frame
/// and opens the hold (the flag alone cannot tell a new frame from an
/// abandoned one still open), and the flag down closes it.
pub fn follow_frame(hold: &mut vt::FrameHold, seen: &mut u32, frames: u32, open: bool) {
    if frames != *seen {
        *seen = frames;
        hold.open();
    }
    if !open {
        hold.close();
    }
}

/// HALCYON-SCALE 6: the cell advance that the console draws with. `font` is
/// the setting, the size on a display of 100%; one of `pct` percent gets the
/// product, or the largest baked size under it. A larger letter is worth no
/// line that breaks, so it has to leave 80 columns and 24 rows. `font` itself
/// is returned whether it fits or not.
pub fn advance_at(font: u8, pct: u16, w: usize, h: usize) -> u8 {
    let want = (usize::from(font) * usize::from(pct) + 50) / 100;
    let baked = cornucopia::SCALE_ADVANCES.iter().chain(cornucopia::ADVANCES.iter()).copied();
    let fits = |a: u8| {
        let at = cornucopia::Atlas::scaled(a);
        w / at.cell_w() >= 80 && h / at.cell_h() >= 24
    };
    baked.filter(|&a| usize::from(a) <= want && a > font).find(|&a| fits(a)).unwrap_or(font)
}

#[cfg(test)]
mod tests {
    use super::*;

    const T: u64 = 5_000_000_000;

    // At 100% a cell is what the setting says, in any window. A display of
    // twice the pixels gets twice the cell, as long as 80 x 24 stay.
    #[test]
    fn the_cells_follow_the_displays_scale_as_long_as_80_by_24_stay() {
        for f in cornucopia::ADVANCES {
            for (w, h) in [(320, 200), (1280, 800), (2560, 1600), (3840, 2160)] {
                assert_eq!(advance_at(f, 100, w, h), f, "{f} on {w}x{h}");
            }
        }
        let on = |pct| advance_at(10, pct, 2560, 1600);
        assert_eq!([on(100), on(125), on(150), on(175), on(200)], [10, 13, 15, 18, 20]);
        assert_eq!(cornucopia::ADVANCES.map(|f| advance_at(f, 200, 2560, 1600)), [20, 18, 15, 13, 12]);
        for f in cornucopia::ADVANCES {
            for pct in [100, 125, 150, 175, 200] {
                for (w, h) in (0..=400).flat_map(|i| [(i * 7, 1600), (2560, i * 5)]) {
                    let a = advance_at(f, pct, w, h);
                    let cell = render::Metrics::of(a);
                    assert!(cornucopia::Atlas::is_baked(a) && cell.cell_w == usize::from(a));
                    assert!(a >= f && u32::from(a) * 100 <= u32::from(f) * u32::from(pct) + 50, "{f} at {pct}%: {a}");
                    let left = (w / cell.cell_w, h / cell.cell_h);
                    assert!(a == f || (left.0 >= 80 && left.1 >= 24), "{f} at {pct}% on {w}x{h}: {a} leaves {left:?}");
                }
            }
        }
        // A window a pixel short of 80 columns of 20 gets the next size down.
        assert_eq!(advance_at(10, 200, 1600, 1600), 20);
        assert_eq!(advance_at(10, 200, 1599, 1600), 18);
        assert_eq!(advance_at(10, 200, 2560, 24 * 44), 20);
        assert_eq!(advance_at(10, 200, 2560, 24 * 44 - 1), 18);
        assert_eq!(advance_at(10, 200, 799, 1600), 10);
    }

    // A frame that opened and closed between two passes is whole: no hold.
    #[test]
    fn a_frame_that_closed_between_passes_is_painted_at_once() {
        let (mut h, mut seen) = (vt::FrameHold::default(), 0);
        follow_frame(&mut h, &mut seen, 1, false);
        assert!(!h.holds(T));
    }

    // A frame the bound abandoned is not held again while it stays open,
    // but the next one is, even when the flag never dropped between passes.
    #[test]
    fn an_abandoned_frame_is_not_held_again_but_the_next_one_is() {
        let (mut h, mut seen) = (vt::FrameHold::default(), 0);
        follow_frame(&mut h, &mut seen, 1, true);
        assert!(h.holds(T));
        assert!(!h.holds(T + vt::SYNC_HOLD_NS), "the bound abandons it");
        h.painted();
        follow_frame(&mut h, &mut seen, 1, true);
        assert!(!h.holds(T + vt::SYNC_HOLD_NS + 1), "the same frame");
        follow_frame(&mut h, &mut seen, 2, true);
        assert!(h.holds(T + vt::SYNC_HOLD_NS + 2), "a new frame");
    }
}

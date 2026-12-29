//! The strip that a screen shows while both disks are gone (docs/BOARD-CARD-LOSS.md). Whoever paints it needs no font: the
//! sentence is a picture for each scale of a display.

/// The colours of the strip and of the sentence on it, the same on the trusted screen and in the normal session.
pub const GROUND: u32 = 0xff4a_2119;
pub const INK: u32 = 0xffdc_e0dc;

/// In layout pixels: how high the strip is, and how far under its top the sentence's box begins.
pub const ROWS: u32 = 20;
pub const ABOVE: u32 = 2;

pub struct Picture {
    pub pct: u16,
    pub w: u32,
    pub h: u32,
    /// Where it begins in `ALPHA`, row by row.
    pub at: usize,
}
include!("words.rs");
pub(crate) const ALPHA: &[u8] = include_bytes!("words.bin");

/// A length of the layout in pixels at `pct`, a half up.
const fn px(layout: u32, pct: u16) -> u32 {
    (layout * pct as u32 + 50) / 100
}

/// How high the strip is on a display at `pct`.
pub const fn rows(pct: u16) -> u32 {
    px(ROWS, pct)
}

/// The largest picture that is made for no more than `pct`.
pub fn picture(pct: u16) -> &'static Picture {
    PICTURES.iter().rev().find(|p| p.pct <= pct).unwrap_or(&PICTURES[0])
}

fn over(alpha: u8) -> u32 {
    let a = alpha as u32;
    [0, 8, 16].iter().fold(0xff00_0000, |to, s| to | ((((INK >> s) & 255) * a + ((GROUND >> s) & 255) * (255 - a) + 127) / 255) << s)
}

/// Every pixel of a strip that is `w` wide and `h` high at `pct`, once each. The sentence stands in the middle, on a whole
/// pixel of the layout as the trusted screen's does; of one that is too long the start is seen, and what does not fit below
/// is cut.
pub fn paint(pct: u16, w: u32, h: u32, mut put: impl FnMut(u32, u32, u32)) {
    let p = picture(pct);
    let (middle, top) = (w.saturating_sub(p.w) / 2, px(ABOVE, pct));
    let left = middle - middle % (p.pct as u32 / 100);
    for y in 0..h {
        for x in 0..w {
            let inside = (left..left + p.w).contains(&x) && (top..top + p.h).contains(&y);
            let alpha = if inside { ALPHA[p.at + ((y - top) * p.w + x - left) as usize] } else { 0 };
            put(x, y, over(alpha));
        }
    }
}

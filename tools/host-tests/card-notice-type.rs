// The strip's sentence against the same sentence in the trusted screen's own type (usr/lictor/src/typography.rs), pixel for pixel.
// Where two letters touch, that screen rounds twice and the picture once: a level of a colour, in a few pixels.
// tools/test-card-notice.py compiles it with TYPOGRAPHY as that file's place.
extern crate card_notice;
#[path = "typography.rs"]
#[allow(dead_code)]
mod typography;
use card_notice::{strip, WORDS};
use typography::Font;

// As Lictor's Canvas::text puts a line on its ground (usr/lictor/src/render.rs).
fn text(on: &mut [u32], w: usize, k: usize, mut x: usize, y: usize) {
    for ch in WORDS.chars() {
        let (advance, gw, gh, alpha) = typography::glyph(Font::Label, k, ch);
        for yy in 0..gh * k {
            for xx in 0..gw * k {
                let a = alpha[yy * gw * k + xx] as u32;
                if a == 0 { continue; }
                let at = (y * k + yy) * w + x * k + xx - 2 * k;
                let (old, mut new) = (on[at], 0xff00_0000);
                for s in [0, 8, 16] { new |= ((((strip::INK >> s) & 255) * a + ((old >> s) & 255) * (255 - a) + 127) / 255) << s; }
                on[at] = new;
            }
        }
        x += advance;
    }
}

fn main() {
    let mut bad = 0;
    for k in [1usize, 2] {
        let pct = 100 * k as u16;
        let (w, h) = (strip::picture(pct).w as usize + 200 * k, strip::rows(pct) as usize);
        let mut ours = vec![0u32; w * h];
        strip::paint(pct, w as u32, h as u32, |x, y, c| ours[y as usize * w + x as usize] = c);
        let mut theirs = vec![strip::GROUND; w * h];
        // The box begins where the picture does, and two pixels of it are the room before the first letter.
        let left = (w - strip::picture(pct).w as usize) / 2 + 2 * k;
        assert_eq!(left % k, 0, "the sentence does not begin on a pixel of the layout");
        text(&mut theirs, w, k, left / k, strip::ABOVE as usize);
        let far = |a: u32, b: u32| [0, 8, 16, 24].iter().any(|s| ((a >> s) & 255).abs_diff((b >> s) & 255) > 1);
        let near = ours.iter().zip(&theirs).filter(|(a, b)| a != b && !far(**a, **b)).count();
        let other = ours.iter().zip(&theirs).filter(|(a, b)| far(**a, **b)).count();
        let ink = theirs.iter().filter(|c| **c != strip::GROUND).count();
        println!("at {pct}: {other} of {} pixels differ, {near} by one level, {ink} have ink", w * h);
        if other != 0 || near > 4 || ink < 1500 * k { bad = 1; }
    }
    std::process::exit(bad);
}

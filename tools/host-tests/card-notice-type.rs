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

// The trusted screen's strip (usr/lictor/src/render.rs, card_strip): its type centred in whole pixels of the layout.
fn trusted(w: usize, k: usize) -> Vec<u32> {
    let mut on = vec![strip::GROUND; w * strip::ROWS as usize * k];
    let x = (w / k - typography::width(Font::Label, WORDS, 0)) / 2;
    text(&mut on, w, k, x, strip::ABOVE as usize);
    on
}

fn painted(pct: u16, w: usize) -> Vec<u32> {
    let h = strip::rows(pct) as usize;
    let mut on = vec![0u32; w * h];
    strip::paint(pct, w as u32, h as u32, |x, y, c| on[y as usize * w + x as usize] = c);
    on
}

/// A screen of `w` by 200 with `strip` from row `at` down, and the strip's own ground nowhere else.
fn screen(name: &str, w: usize, at: usize, strip: &[u32]) {
    let mut out = format!("P6\n{w} 200\n255\n").into_bytes();
    for i in 0..w * 200 {
        let c = if (at * w..at * w + strip.len()).contains(&i) { strip[i - at * w] } else { (i as u32 % 97) * 0x01_0203 };
        out.extend([(c >> 16) as u8, (c >> 8) as u8, c as u8]);
    }
    std::fs::write(name, out).unwrap();
}

fn main() {
    let mut bad = 0;
    for (k, widths) in [(1usize, [800, 1280, 1281]), (2, [1600, 2560, 1603])] {
        let pct = 100 * k as u16;
        for w in widths {
            let (ours, theirs) = (painted(pct, w), trusted(w, k));
            let far = |a: u32, b: u32| [0, 8, 16, 24].iter().any(|s| ((a >> s) & 255).abs_diff((b >> s) & 255) > 1);
            let near = ours.iter().zip(&theirs).filter(|(a, b)| a != b && !far(**a, **b)).count();
            let other = ours.iter().zip(&theirs).filter(|(a, b)| far(**a, **b)).count();
            let ink = theirs.iter().filter(|c| **c != strip::GROUND).count();
            println!("at {pct}, {w} wide: {other} of {} pixels differ, {near} by one level, {ink} have ink", ours.len());
            if ours.len() != theirs.len() || other != 0 || near > 4 || ink < 1500 * k { bad = 1; }
        }
    }
    // Pictures of a screen for tools/interactive/gfx_notice.py to read, when a place for them is named.
    if let Some(dir) = std::env::args().nth(1) {
        for (pct, w) in [(100u16, 1280), (125, 1281), (150, 1920), (175, 2240), (200, 2560)] {
            screen(&format!("{dir}/ours-{pct}.ppm"), w, 34, &painted(pct, w));
        }
        for k in [1usize, 2] { screen(&format!("{dir}/theirs-{}.ppm", 100 * k), 1280 * k, 48 * k, &trusted(1280 * k, k)); }
    }
    std::process::exit(bad);
}

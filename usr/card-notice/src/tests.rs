use crate::{seen, strip, watch, Seen, World, LINE, WORDS};
use std::string::{String, ToString};
use std::vec;
use std::vec::Vec;

const HUP: i16 = 0x10;

#[derive(Default)]
struct Made {
    comes: Vec<Seen>,
    waits: usize,
    deaf: bool,
    told: Vec<String>,
    logged: Vec<String>,
}

impl World for Made {
    fn wait(&mut self) -> Seen {
        self.waits += 1;
        assert!(self.told.is_empty() && self.logged.is_empty(), "it goes on after its word");
        *self.comes.get(self.waits - 1).expect("it waits on, and nothing comes any more")
    }
    fn tell(&mut self, line: &str) -> bool {
        self.told.push(line.to_string());
        !self.deaf
    }
    fn log(&mut self, why: &str) {
        self.logged.push(why.to_string());
    }
}

fn run(comes: &[Seen], deaf: bool) -> (i64, Made) {
    let mut w = Made { comes: comes.to_vec(), deaf, ..Made::default() };
    let rc = watch(&mut w);
    (rc, w)
}

#[test]
fn the_words_are_those_that_were_voted() {
    assert_eq!(WORDS, "Both disks are unavailable until restart. Unsaved changes may be lost.");
    assert_eq!(LINE.strip_prefix("\r\n").and_then(|l| l.strip_suffix("\r\n")), Some(WORDS));
}

#[test]
fn the_end_is_told_once_and_nothing_goes_to_the_log() {
    let (rc, w) = run(&[Seen::Over], false);
    assert_eq!((rc, w.waits, w.told.as_slice(), w.logged.len()), (0, 1, [LINE.to_string()].as_slice(), 0));
}

#[test]
fn it_waits_as_long_as_nothing_comes() {
    let mut comes = std::vec![Seen::Nothing; 1000];
    comes.push(Seen::Over);
    let (rc, w) = run(&comes, false);
    assert_eq!((rc, w.waits, w.told.len()), (0, 1001, 1));
}

#[test]
fn a_broken_pipe_is_no_loss() {
    for comes in [&[Seen::Wrong][..], &[Seen::Nothing, Seen::Wrong]] {
        let (rc, w) = run(comes, false);
        assert_eq!((rc, w.told.len(), w.logged.len()), (1, 0, 1));
    }
}

#[test]
fn a_console_that_takes_nothing_is_told_of_in_the_log() {
    let (rc, w) = run(&[Seen::Over], true);
    assert_eq!((rc, w.told.len(), w.logged.len()), (1, 1, 1));
}

#[test]
fn only_the_end_of_the_writers_is_the_end() {
    assert_eq!(seen(1, HUP, HUP), Seen::Over);
    assert_eq!(seen(0, 0, HUP), Seen::Nothing);
    // Something to read, with and without an end behind it; an error; no such descriptor; a poll that fails or counts wrong.
    for (ready, bits) in [(1, 0x1), (1, 0x1 | HUP), (1, 0x8), (1, 0x8 | HUP), (1, 0x20), (1, 0), (-1, 0), (-1, HUP), (2, HUP)] {
        assert_eq!(seen(ready, bits, HUP), Seen::Wrong, "{ready} {bits:#x}");
    }
}

/// A strip as a screen would have it, and how often each pixel was written.
fn painted(pct: u16, w: u32, h: u32) -> Vec<u32> {
    let mut on = vec![None; (w * h) as usize];
    strip::paint(pct, w, h, |x, y, c| assert!(x < w && y < h && on[(y * w + x) as usize].replace(c).is_none(), "{x},{y} twice or outside"));
    on.into_iter().map(|c| c.expect("a pixel nobody painted")).collect()
}

#[test]
fn the_pictures_are_the_sentences() {
    assert_eq!(strip::BAKED, WORDS, "baked for other words: tools/bake-card-notice.py");
    let mut end = 0;
    for (p, pct) in strip::PICTURES.iter().zip([100u32, 125, 150, 175, 200]) {
        assert_eq!((p.pct as u32, p.at), (pct, end));
        assert_eq!((p.w, p.h), ((379 * pct).div_ceil(100), (17 * pct).div_ceil(100)));
        end += (p.w * p.h) as usize;
    }
    assert_eq!(end, strip::ALPHA.len());
    let hash = strip::ALPHA.iter().fold(0xcbf29ce484222325u64, |h, b| (h ^ *b as u64).wrapping_mul(0x100000001b3));
    assert_eq!(hash, strip::HASH, "the pictures are not those that their places were baked with");
}

#[test]
fn a_strip_holds_its_sentence_at_every_scale() {
    // The colours that were voted, and where the sentence's box begins.
    assert_eq!((strip::GROUND, strip::INK), (0xff4a2119, 0xffdce0dc));
    for (pct, rows, top) in [(100, 20, 2), (125, 25, 3), (150, 30, 3), (175, 35, 4), (200, 40, 4)] {
        assert_eq!(strip::rows(pct), rows);
        let p = strip::picture(pct);
        assert_eq!(p.pct, pct);
        let w = p.w + 101;
        let on = painted(pct, w, rows);
        // The ground all around it, and ink in its box alone, which has the same room on both sides but for one pixel.
        let ink: Vec<(u32, u32)> = (0..rows * w).filter(|i| on[*i as usize] != strip::GROUND).map(|i| (i % w, i / w)).collect();
        let (x0, x1) = (ink.iter().map(|i| i.0).min().unwrap(), ink.iter().map(|i| i.0).max().unwrap());
        let (y0, y1) = (ink.iter().map(|i| i.1).min().unwrap(), ink.iter().map(|i| i.1).max().unwrap());
        assert!(x0 >= 50 && x1 < 50 + p.w && y0 >= 2 && y1 < rows - 1, "at {pct}: {x0}..{x1}, {y0}..{y1}");
        let first = strip::ALPHA[p.at..].iter().position(|a| *a != 0).unwrap() as u32 / p.w;
        assert_eq!(y0, top + first, "at {pct}");
        assert!(x0.abs_diff(w - 1 - x1) <= 4 * pct as u32 / 100, "at {pct}: {x0} and {}", w - 1 - x1);
        assert!(on.contains(&strip::INK), "no stem is full at {pct}");
        // The same amount of ink for its size as at 100, within two in a hundred.
        let much = |pct: u16| { let p = strip::picture(pct); strip::ALPHA[p.at..][..(p.w * p.h) as usize].iter().map(|a| *a as f64).sum::<f64>() / (pct as f64).powi(2) };
        assert!((much(pct) / much(100) - 1.0).abs() < 0.02, "at {pct}");
    }
    assert_eq!((strip::picture(0).pct, strip::picture(124).pct, strip::picture(999).pct), (100, 100, 200));
}

#[test]
fn a_small_display_shows_the_start_and_no_more() {
    let p = strip::picture(100);
    let (whole, narrow) = (painted(100, p.w, 20), painted(100, 60, 20));
    for y in 0..20 {
        assert_eq!(narrow[y * 60..][..60], whole[y * p.w as usize..][..60], "row {y}");
    }
    assert_eq!(painted(100, p.w, 9), whole[..9 * p.w as usize]);
    assert!(painted(100, 0, 20).is_empty() && painted(100, 60, 0).is_empty());
}

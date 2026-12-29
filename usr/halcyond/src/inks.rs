// The palettes that a terminal's host may still write in.
//
// A new theme reaches a tile at once and its terminal's host a little later, for
// the two are processes. A cell carries colours, not the names of colours, so what
// the host wrote in between is in the old ink; the host's repaint heals the screen,
// but nothing repaints a row that has left it. The host goes over with one repaint
// of every cell, so all the cells of one record are in one palette. It may pass
// over a palette when the next one is there already.
//
// A program that paints in a passed-over palette's colours while the host is
// behind cannot be told from a host that writes in it: its colours are taken for
// the theme's too, until the host's next repaint shows a plain cell.

use alloc::vec::Vec;
use vt::{remap_color, Cell, Palette};

/// More picks than this while a host is behind: some of those that it may still go
/// over to are forgotten, and rows in one of them stay as they came.
const BEHIND_MOST: usize = 8;

pub struct Inks {
    now: Palette,
    /// What the host writes in when that is not `now`, then what it may go over to
    /// before `now`, in the order of the picks.
    behind: Vec<Palette>,
}

/// The ink and ground of a cell that no program coloured.
fn plain(p: &Palette) -> (u32, u32) {
    (p.fg, p.bg)
}

fn has(p: &Palette, c: u32) -> bool {
    c == p.fg || c == p.bg || p.ansi.contains(&c)
}

/// Whether a cell in `ink` was written in `next` and not in `front`.
fn tells(ink: (u32, u32), next: &Palette, front: &Palette) -> bool {
    let own = |c: u32| has(next, c) && !has(front, c);
    (ink == plain(next) && ink != plain(front)) || own(ink.0) || own(ink.1)
}

impl Inks {
    pub fn new(now: Palette) -> Inks {
        Inks { now, behind: Vec::new() }
    }

    /// The tile has another palette, and its host will be told.
    pub fn turn(&mut self, new: Palette) {
        let old = core::mem::replace(&mut self.now, new);
        // With the same plain cell the host's repaint may be empty, and there would
        // be no telling when it has gone over.
        if plain(&old) == plain(&new) {
            return;
        }
        if self.behind.len() == BEHIND_MOST {
            self.behind.remove(1);
        }
        self.behind.push(old);
    }

    /// The cells of one record are here: whether they are to be put into the
    /// present palette (`bring`).
    pub fn see<'c>(&mut self, cells: impl Iterator<Item = &'c Cell>) -> bool {
        if self.behind.is_empty() {
            return false;
        }
        let mut last = None;
        for c in cells {
            let ink = (c.fg, c.bg);
            if last.replace(ink) == Some(ink) {
                continue;
            }
            // The first of them that it can be: from there the host may go on.
            while let Some(front) = self.behind.first() {
                let later = self.behind.iter().skip(1).chain([&self.now]);
                let Some(n) = later.enumerate().find(|(_, p)| tells(ink, p, front)).map(|(n, _)| n + 1) else { break };
                self.behind.drain(..n);
            }
        }
        self.behind.first().is_some_and(|front| *front != self.now)
    }

    pub fn bring<'c>(&self, cells: impl Iterator<Item = &'c mut Cell>) {
        let Some(front) = self.behind.first() else { return };
        for c in cells {
            c.fg = remap_color(*front, self.now, c.fg);
            c.bg = remap_color(*front, self.now, c.bg);
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use alloc::vec;

    /// A palette of its own colours, `n` in each.
    fn pal(n: u32) -> Palette {
        let mut ansi = [0; 16];
        for (i, a) in ansi.iter_mut().enumerate() {
            *a = 0xff00_0000 | n << 8 | (i as u32 + 2);
        }
        Palette { fg: 0xff00_0000 | n << 8, bg: 0xff00_0001 | n << 8, ansi }
    }

    /// A row as a program leaves it: plain, with one letter in red.
    fn row(p: &Palette) -> Vec<Cell> {
        let cell = |fg| Cell { ch: 'x', fg, bg: p.bg, attrs: 0, span: 0 };
        vec![cell(p.fg), cell(p.ansi[1]), cell(p.fg)]
    }

    fn landed(inks: &mut Inks, p: &Palette) -> Vec<Cell> {
        let mut cells = row(p);
        if inks.see(cells.iter()) {
            inks.bring(cells.iter_mut());
        }
        cells
    }

    #[test]
    fn a_row_in_the_old_ink_lands_in_the_new() {
        let (a, b, c) = (pal(1), pal(2), pal(3));
        let mut inks = Inks::new(a);
        assert_eq!(landed(&mut inks, &a), row(&a));
        inks.turn(b);
        assert_eq!(landed(&mut inks, &a), row(&b), "the host has not heard of it");
        inks.turn(c);
        assert_eq!(landed(&mut inks, &a), row(&c), "nor of the next one");
        assert_eq!(landed(&mut inks, &b), row(&c), "it took the first of the two");
        assert_eq!(landed(&mut inks, &c), row(&c));
        assert!(inks.behind.is_empty(), "it is where the tile is");
        // From here an old colour is a program's own.
        assert_eq!(landed(&mut inks, &a), row(&a));
    }

    /// Two themes may have a colour in common. A cell in it is of the first that
    /// the host can have gone over to, and by its ground it may be of a later one.
    #[test]
    fn a_colour_that_two_themes_share_is_the_first_ones() {
        let (a, mut b, c) = (pal(1), pal(2), pal(3));
        b.ansi[1] = c.ansi[1];
        let red = |p: &Palette| vec![Cell { ch: 'x', fg: c.ansi[1], bg: p.bg, attrs: 0, span: 0 }];
        let land = |inks: &mut Inks, mut cells: Vec<Cell>| {
            if inks.see(cells.iter()) {
                inks.bring(cells.iter_mut());
            }
            cells
        };
        let mut inks = Inks::new(a);
        inks.turn(b);
        inks.turn(c);
        assert_eq!(land(&mut inks, red(&b)), red(&c), "of the first, to be brought on");
        assert_eq!(inks.behind.len(), 1);
        assert_eq!(land(&mut inks, red(&c)), red(&c));
        assert!(inks.behind.is_empty(), "the ground is the last one's");
        // Both steps by one cell.
        let mut inks = Inks::new(a);
        inks.turn(b);
        inks.turn(c);
        assert_eq!(land(&mut inks, red(&c)), red(&c));
        assert!(inks.behind.is_empty(), "past the first at once");
    }

    /// There and back again: a row in the first theme says nothing, for the host
    /// may not have moved yet, and what it wrote on the way is still to come.
    #[test]
    fn a_theme_that_comes_back_is_not_known_by_its_plain_cell() {
        let (a, b) = (pal(1), pal(2));
        let mut inks = Inks::new(a);
        inks.turn(b);
        inks.turn(a);
        assert_eq!(landed(&mut inks, &a), row(&a));
        assert_eq!(landed(&mut inks, &b), row(&a), "written on the way");
        assert_eq!(landed(&mut inks, &a), row(&a));
        assert!(inks.behind.is_empty());
    }

    #[test]
    fn a_host_may_pass_over_a_palette() {
        let (a, b, c) = (pal(1), pal(2), pal(3));
        let mut inks = Inks::new(a);
        inks.turn(b);
        inks.turn(c);
        assert_eq!(landed(&mut inks, &c), row(&c));
        assert!(inks.behind.is_empty());
        // There and back: the host heard of both at once and has nothing to repaint.
        inks.turn(a);
        inks.turn(c);
        assert_eq!(landed(&mut inks, &c), row(&c));
        inks.turn(b);
        assert_eq!(landed(&mut inks, &c), row(&b));
        assert_eq!(landed(&mut inks, &b), row(&b));
        assert!(inks.behind.is_empty());
    }

    /// A light theme that is the dark one turned round has no colour of its own.
    #[test]
    fn a_theme_of_the_same_colours_is_known_by_its_plain_cell() {
        let mut a = pal(1);
        (a.ansi[0], a.ansi[7]) = (a.bg, a.fg);
        let b = Palette { fg: a.bg, bg: a.fg, ansi: a.ansi };
        let mut inks = Inks::new(a);
        inks.turn(b);
        assert_eq!(landed(&mut inks, &a)[0], row(&b)[0]);
        assert_eq!(landed(&mut inks, &b)[0], row(&b)[0]);
        assert!(inks.behind.is_empty());
    }

    #[test]
    fn a_screen_without_a_plain_cell_tells_too() {
        let (a, b) = (pal(1), pal(2));
        let bar = |p: &Palette| vec![Cell { ch: 'x', fg: p.ansi[7], bg: p.ansi[4], attrs: 0, span: 0 }];
        let mut inks = Inks::new(a);
        inks.turn(b);
        for (from, still) in [(&a, 1), (&b, 0)] {
            let mut cells = bar(from);
            if inks.see(cells.iter()) {
                inks.bring(cells.iter_mut());
            }
            assert_eq!(cells, bar(&b));
            assert_eq!(inks.behind.len(), still);
        }
    }

    /// Nothing would say when the host has gone over.
    #[test]
    fn a_theme_with_the_same_plain_cell_is_not_waited_for() {
        let a = pal(1);
        let b = Palette { ansi: pal(2).ansi, ..a };
        let mut inks = Inks::new(a);
        inks.turn(b);
        assert!(inks.behind.is_empty());
        assert_eq!(landed(&mut inks, &b), row(&b));
    }

    #[test]
    fn a_host_that_stands_still_costs_little() {
        let mut inks = Inks::new(pal(0));
        for n in 1..100 {
            inks.turn(pal(n));
        }
        assert_eq!(inks.behind.len(), BEHIND_MOST);
        assert_eq!(landed(&mut inks, &pal(0)), row(&pal(99)), "what it writes in is kept");
        assert_eq!(landed(&mut inks, &pal(98)), row(&pal(99)), "and the last ones");
    }
}

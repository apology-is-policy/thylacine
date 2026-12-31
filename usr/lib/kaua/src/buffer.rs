// kaua::buffer -- the cell grid + the diff that drives flicker-free rendering.
//
// Immediate-mode: each frame the app redraws the whole back buffer; the
// backend (T-1b) diffs it against the front buffer and emits only the changed
// cells (the ratatui model). A Buffer is a pure value -- no terminal, fully
// host-testable.

use alloc::vec::Vec;

use crate::rect::Rect;
use crate::style::Style;

/// The symbol of the second cell of a wide letter: the letter is drawn over both.
const REST: char = '\0';

/// One screen cell: a character + its appearance. A letter takes the cells that
/// `vt::char_width` gives it, as on the terminal: a wide one has this cell and the
/// one behind it, and a mark is folded into its letter, or lost where no one
/// character is the two (`vt::composed`), for a cell of the terminal holds one too.
#[derive(Clone, PartialEq, Eq, Debug)]
pub struct Cell {
    pub symbol: char,
    pub style: Style,
}

impl Cell {
    pub fn new(symbol: char, style: Style) -> Self {
        Cell { symbol, style }
    }

    /// Whether this is the second cell of the wide letter before it.
    pub fn is_rest(&self) -> bool {
        self.symbol == REST
    }

    fn is_wide(&self) -> bool {
        vt::char_width(self.symbol) == 2
    }
}

impl Default for Cell {
    fn default() -> Self {
        Cell {
            symbol: ' ',
            style: Style::new(),
        }
    }
}

/// A row-major grid of `Cell`s covering `area`.
#[derive(Clone, PartialEq, Eq, Debug)]
pub struct Buffer {
    pub area: Rect,
    pub content: Vec<Cell>,
}

impl Buffer {
    /// An empty (space-filled, default-style) buffer over `area`.
    pub fn empty(area: Rect) -> Self {
        Self::filled(area, Cell::default())
    }

    pub fn filled(area: Rect, cell: Cell) -> Self {
        let n = area.area() as usize;
        Buffer {
            area,
            content: alloc::vec![cell; n],
        }
    }

    /// Linear index of `(x, y)`; `None` if outside `area`.
    pub fn index_of(&self, x: u16, y: u16) -> Option<usize> {
        if !self.area.contains(x, y) {
            return None;
        }
        let col = (x - self.area.x) as usize;
        let row = (y - self.area.y) as usize;
        Some(row * self.area.width as usize + col)
    }

    pub fn get(&self, x: u16, y: u16) -> Option<&Cell> {
        self.index_of(x, y).map(|i| &self.content[i])
    }

    /// Set one cell, and with a wide letter the one behind it; a no-op if `(x, y)`
    /// is out of bounds. Half a letter cannot be shown: what is left of one that is
    /// written over is a blank, and so is one with no room for its second half, or a
    /// mark with no letter. A second half says nothing of its own.
    pub fn set_cell(&mut self, x: u16, y: u16, cell: Cell) {
        let Some(i) = self.index_of(x, y).filter(|_| !cell.is_rest()) else { return };
        if self.content[i].is_rest() {
            self.content[i - 1].symbol = ' ';
        }
        let (style, wide) = (cell.style, cell.is_wide());
        let next = self.index_of(x.saturating_add(1), y);
        self.content[i] = cell;
        if vt::char_width(self.content[i].symbol) == 0 {
            self.content[i].symbol = ' ';
        }
        let Some(next) = next else {
            if wide {
                self.content[i].symbol = ' ';
            }
            return;
        };
        if wide {
            let after = self.index_of(x.saturating_add(2), y);
            if let Some(after) = after.filter(|a| self.content[*a].is_rest()) {
                self.content[after].symbol = ' ';
            }
            self.content[next] = Cell::new(REST, style);
        } else if self.content[next].is_rest() {
            self.content[next].symbol = ' ';
        }
    }

    /// Write `s` from `(x, y)`, clipped to the row's right edge. Returns the x just
    /// past the last written cell.
    pub fn set_str(&mut self, x: u16, y: u16, s: &str, style: Style) -> u16 {
        self.set_run(x, y, self.area.right(), s, style)
    }

    /// Write `s` from `(x, y)` up to `max_x`, each letter in its cells. A wide letter
    /// with room for half of it is a blank and ends the text, and a mark goes to the
    /// letter before it. Returns the x just past the last written cell.
    pub fn set_run(&mut self, x: u16, y: u16, max_x: u16, s: &str, style: Style) -> u16 {
        let (mut cx, mut last) = (x, None);
        for ch in s.chars() {
            let w = vt::char_width(ch) as u16;
            if w == 0 {
                if let Some(i) = last.and_then(|x| self.index_of(x, y)) {
                    let one = vt::composed(self.content[i].symbol, ch);
                    self.content[i].symbol = one.unwrap_or(self.content[i].symbol);
                }
                continue;
            }
            if cx >= max_x {
                break;
            }
            if w > max_x - cx {
                self.set_cell(cx, y, Cell::new(' ', style));
                return cx + 1;
            }
            self.set_cell(cx, y, Cell::new(ch, style));
            last = Some(cx);
            cx = cx.saturating_add(w);
        }
        cx
    }

    /// Reset every cell to the default (space, default style).
    pub fn reset(&mut self) {
        for c in self.content.iter_mut() {
            *c = Cell::default();
        }
    }

    /// Resize to `area`, reallocating + clearing. A resize discards content;
    /// the caller redraws (immediate-mode, so that is expected).
    pub fn resize(&mut self, area: Rect) {
        self.area = area;
        self.content.clear();
        self.content.resize(area.area() as usize, Cell::default());
    }

    /// The cells that differ from `prev` (the on-screen front buffer), as
    /// `(x, y, &Cell)` updates -- exactly what the backend emits. Areas must
    /// match; a size change is a full repaint (empty diff + a caller-driven
    /// clear), so this returns nothing in that case.
    pub fn diff<'a>(&'a self, prev: &Buffer) -> Vec<(u16, u16, &'a Cell)> {
        let mut out = Vec::new();
        if self.area != prev.area {
            return out;
        }
        let w = self.area.width as usize;
        for (i, (cur, old)) in self.content.iter().zip(prev.content.iter()).enumerate() {
            if cur != old {
                let x = self.area.x + (i % w) as u16;
                let y = self.area.y + (i / w) as u16;
                out.push((x, y, cur));
            }
        }
        out
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::style::{Color, Style};

    fn area() -> Rect {
        Rect::new(0, 0, 10, 3)
    }

    fn text(b: &Buffer, y: u16) -> alloc::string::String {
        (0..b.area.width).map(|x| b.get(x, y).unwrap()).filter(|c| !c.is_rest()).map(|c| c.symbol).collect()
    }

    #[test]
    fn a_cell_holds_no_lone_mark() {
        let mut b = Buffer::empty(Rect::new(0, 0, 3, 1));
        for mark in ['\u{301}', '\u{941}'] {
            b.set_cell(1, 0, Cell::new(mark, Style::default()));
            assert_eq!(b.get(1, 0).unwrap().symbol, if vt::char_width(mark) == 0 { ' ' } else { mark }, "{mark:?}");
        }
        assert_eq!(vt::char_width('\u{301}'), 0);
    }

    #[test]
    fn a_letter_takes_the_cells_that_the_terminal_gives_it() {
        let mut b = Buffer::empty(area());
        let st = Style::new();
        assert_eq!(b.set_str(0, 0, "e\u{301}t\u{65e5}!", st), 5);
        assert_eq!(text(&b, 0), "\u{e9}t\u{65e5}!     ");
        assert!(b.get(3, 0).unwrap().is_rest());
        assert_eq!(b.set_str(8, 0, "a\u{65e5}b", st), 10, "half a letter ends the text");
        assert_eq!(text(&b, 0), "\u{e9}t\u{65e5}!   a ");
        assert_eq!(b.set_run(0, 1, 4, "\u{65e5}\u{672c}\u{8a9e}", st), 4);
        assert_eq!(text(&b, 1), "\u{65e5}\u{672c}      ");
        assert_eq!(b.set_str(0, 2, "\u{301}x\u{302}y", st), 2, "a mark with no letter, and one that no character has");
        assert_eq!(text(&b, 2), "xy        ");
    }

    #[test]
    fn no_half_of_a_letter_stays() {
        let st = Style::new();
        for (x, s, want) in [(0, "a", "a \u{672c}      "), (1, "a", " a\u{672c}      "), (1, "\u{8a9e}", " \u{8a9e}       "), (2, "a", "\u{65e5}a       "), (3, "ab", "\u{65e5} ab     ")] {
            let mut b = Buffer::empty(area());
            b.set_str(0, 0, "\u{65e5}\u{672c}", st);
            b.set_str(x, 0, s, st);
            assert_eq!(text(&b, 0), want, "{x} {s}");
            assert!(!(0..10).any(|x| b.get(x, 0).unwrap().is_rest() && !b.get(x - 1, 0).unwrap().is_wide()));
        }
    }

    /// What the terminal shows once `out` has been sent to it.
    fn shown(v: &mut vt::Vt, out: &[u8]) -> alloc::vec::Vec<char> {
        v.feed(out);
        v.cells.iter().map(|c| c.ch).collect()
    }

    #[test]
    fn the_terminal_shows_what_the_buffer_holds() {
        const LETTERS: [&str; 9] = ["a", "b", " ", "\u{e9}", "e\u{301}", "\u{65e5}", "\u{ac00}", "\u{1b}", "\u{ff21}"];
        let mut seed = 7u64;
        let mut next = |n: u64| {
            seed = seed.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407);
            (seed >> 33) % n
        };
        for _ in 0..3000 {
            let area = Rect::new(0, 0, 1 + next(12) as u16, 1 + next(3) as u16);
            let mut v = vt::Vt::new(area.width as usize, area.height as usize);
            v.feed(b"\x1b[?7l");
            let mut front = Buffer::empty(area);
            for _ in 0..4 {
                let mut back = front.clone();
                for _ in 0..1 + next(4) {
                    let s: alloc::string::String = (0..next(6)).map(|_| LETTERS[next(9) as usize]).collect();
                    let st = if next(2) == 0 { Style::new() } else { Style::new().fg(Color::Rgb(1, 2, 3)) };
                    back.set_str(next(12) as u16, next(3) as u16, &s, st);
                }
                let mut out = Vec::new();
                if next(4) == 0 {
                    // A full repaint, as after a new size.
                    let w = area.width as usize;
                    let all = back.content.iter().enumerate().map(|(i, c)| ((i % w) as u16, (i / w) as u16, c));
                    crate::encode::render_cells(&mut out, all, &mut None, &mut None);
                } else {
                    crate::encode::render_cells(&mut out, back.diff(&front), &mut None, &mut None);
                }
                let want: Vec<char> = back.content.iter().map(|c| match c.symbol {
                    REST => ' ',
                    '\u{1b}' => '?',
                    c => c,
                }).collect();
                assert_eq!(shown(&mut v, &out), want, "{area:?}");
                front = back;
            }
        }
    }

    #[test]
    fn set_str_and_get() {
        let mut b = Buffer::empty(area());
        b.set_str(0, 0, "hi", Style::new());
        assert_eq!(b.get(0, 0).unwrap().symbol, 'h');
        assert_eq!(b.get(1, 0).unwrap().symbol, 'i');
        assert_eq!(b.get(2, 0).unwrap().symbol, ' ');
    }

    #[test]
    fn set_str_clips_to_row() {
        let mut b = Buffer::empty(area());
        let end = b.set_str(8, 0, "abcd", Style::new());
        assert_eq!(end, 10); // clipped at the right edge
        assert_eq!(b.get(8, 0).unwrap().symbol, 'a');
        assert_eq!(b.get(9, 0).unwrap().symbol, 'b');
        assert!(b.get(10, 0).is_none());
    }

    #[test]
    fn out_of_bounds_is_none() {
        let b = Buffer::empty(area());
        assert!(b.get(10, 0).is_none());
        assert!(b.get(0, 3).is_none());
        assert!(b.index_of(10, 0).is_none());
    }

    #[test]
    fn diff_reports_only_changed_cells() {
        let front = Buffer::empty(area());
        let mut back = front.clone();
        let ember = Style::new().fg(Color::Rgb(224, 120, 64));
        back.set_cell(3, 1, Cell::new('X', ember));
        let d = back.diff(&front);
        assert_eq!(d.len(), 1);
        assert_eq!((d[0].0, d[0].1), (3, 1));
        assert_eq!(d[0].2.symbol, 'X');
        assert_eq!(d[0].2.style.fg, Color::Rgb(224, 120, 64));
    }

    #[test]
    fn diff_empty_when_identical() {
        let front = Buffer::empty(area());
        let back = front.clone();
        assert!(back.diff(&front).is_empty());
    }

    #[test]
    fn diff_is_empty_across_a_resize() {
        let front = Buffer::empty(area());
        let back = Buffer::empty(Rect::new(0, 0, 4, 4));
        assert!(back.diff(&front).is_empty());
    }

    #[test]
    fn resize_changes_area_and_clears() {
        let mut b = Buffer::empty(area());
        b.set_cell(0, 0, Cell::new('Z', Style::new()));
        b.resize(Rect::new(0, 0, 4, 4));
        assert_eq!(b.area.width, 4);
        assert_eq!(b.content.len(), 16);
        assert_eq!(b.get(0, 0).unwrap().symbol, ' ');
    }
}

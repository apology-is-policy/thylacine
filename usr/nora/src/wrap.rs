// nora::wrap -- soft-wrap visual-line math (pure, host-testable).
//
// With wrap ON, a logical line of plain letters occupies ceil(L/tw) visual rows
// at text width `tw` (>= 1), and any line the rows that `cells::rows` cuts it into;
// a blank line is one visual row. The editor scrolls
// and maps the cursor in VISUAL rows (not logical lines) so a long wrapped line
// can never push the cursor off screen -- the (top_row, top_sub) anchor and the
// cursor's (row, sub) are both visual positions. These helpers are the shared
// walk used by `editor::scroll_to` (the scroll anchor) and `view` (the render +
// cursor mapping); keeping them in one place keeps scroll and render agreeing on
// the geometry (a disagreement would desync the on-screen cursor).
//
// A "visual position" is `(row, sub)` with `sub` in `[0, row_rows(row)-1]`; the
// chars shown on that row are those of the line's `sub`-th row.

use alloc::vec::Vec;

use crate::cells;
use crate::text::{Pos, TextBuffer};

/// Visual rows a line of `chars` characters occupies at width `tw`. `tw` is
/// clamped to >= 1; a zero-length line is one visual row.
pub fn line_rows(chars: usize, tw: u16) -> usize {
    let tw = tw.max(1) as usize;
    if chars == 0 {
        1
    } else {
        (chars + tw - 1) / tw
    }
}

/// Visual rows of logical line `row`.
pub fn row_rows(text: &TextBuffer, row: usize, tw: u16) -> usize {
    let line = text.line(row);
    if line.is_ascii() {
        line_rows(line.len(), tw)
    } else {
        cells::rows(line, tw.max(1) as usize).count()
    }
}

/// The sub-row of `line` that shows the character at `col`, and the cells before it on
/// that row; for a column behind the line the last one, and all of its cells.
pub fn place(line: &str, col: usize, tw: u16) -> (usize, usize) {
    let width = tw.max(1) as usize;
    if line.is_ascii() {
        let col = col.min(line.len());
        let sub = (col / width).min(line_rows(line.len(), tw) - 1);
        return (sub, col - sub * width);
    }
    let mut last = (0, 0);
    for (sub, row) in cells::rows(line, width).enumerate() {
        if col < row.end {
            return (sub, cells::before(row.text, col - row.col));
        }
        last = (sub, cells::count(row.text));
    }
    last
}

/// The sub-row of `line` that shows the character at `col`.
pub fn sub_of(line: &str, col: usize, tw: u16) -> usize {
    place(line, col, tw).0
}

/// The cursor's visual position `(row, sub)`. A cursor at `col == char_len` of a
/// line whose length is an exact multiple of `tw` clamps to the last sub-row
/// (so the end-of-full-line cursor shows at the right edge, not on a phantom
/// extra row).
pub fn cursor_visual(text: &TextBuffer, tw: u16) -> (usize, usize) {
    let (row, col) = text.cursor();
    (row, sub_of(text.line(row), col, tw))
}

/// Where `n` visual rows down from `(row, sub)` lead that begin over `cell`: each is a step of its
/// own, onto the letter that is drawn under the last one. `None` when there is no row below. A line
/// is walked once, however many of its rows are passed.
pub fn down(text: &TextBuffer, (row, sub): (usize, usize), mut cell: usize, n: usize, tw: u16) -> Option<Pos> {
    let (mut at, mut left, mut skip) = (None, n, sub + 1);
    for line in row..text.line_count() {
        for r in cells::rows(text.line(line), tw as usize).skip(skip).take(left) {
            let (col, over) = r.over(cell);
            (at, cell) = (Some((line, col)), over);
            left -= 1;
        }
        if left == 0 {
            break;
        }
        skip = 0;
    }
    at
}

/// The same up.
pub fn up(text: &TextBuffer, (row, sub): (usize, usize), mut cell: usize, n: usize, tw: u16) -> Option<Pos> {
    let (mut at, mut left, mut above) = (None, n, sub);
    for line in (0..=row).rev() {
        if line < row {
            above = row_rows(text, line, tw);
        }
        let some = left.min(above);
        let passed: Vec<_> = cells::rows(text.line(line), tw as usize).skip(above - some).take(some).collect();
        for r in passed.iter().rev() {
            let (col, over) = r.over(cell);
            (at, cell) = (Some((line, col)), over);
        }
        left -= some;
        if left == 0 {
            break;
        }
    }
    at
}

/// `n` visual rows before `pos`, or the document's first one.
pub fn back_n(text: &TextBuffer, pos: (usize, usize), n: usize, tw: u16) -> (usize, usize) {
    let ((mut row, mut sub), mut left) = (pos, n);
    while left > sub {
        if row == 0 {
            return (0, 0);
        }
        left -= sub + 1;
        row -= 1;
        sub = row_rows(text, row, tw) - 1;
    }
    (row, sub - left)
}

/// The visual rows from `from` down to `to`, which is not before it; `most` when it is
/// that many or more.
pub fn between(text: &TextBuffer, from: (usize, usize), to: (usize, usize), most: usize, tw: u16) -> usize {
    let ((mut row, mut sub), mut n) = (from, 0);
    while row < to.0 && n < most {
        n += row_rows(text, row, tw).saturating_sub(sub).max(1);
        (row, sub) = (row + 1, 0);
    }
    (n + to.1.saturating_sub(sub)).min(most)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn line_rows_is_ceil_div_with_blank_as_one() {
        assert_eq!(line_rows(0, 10), 1);
        assert_eq!(line_rows(1, 10), 1);
        assert_eq!(line_rows(10, 10), 1);
        assert_eq!(line_rows(11, 10), 2);
        assert_eq!(line_rows(20, 10), 2);
        assert_eq!(line_rows(21, 10), 3);
        // tw clamps to >= 1 (never divides by zero).
        assert_eq!(line_rows(5, 0), 5);
    }

    #[test]
    fn cursor_visual_clamps_full_line_end_to_last_subrow() {
        // line "0123456789" (10 chars), tw 5 -> 2 visual rows.
        let mut t = TextBuffer::new("0123456789");
        t.set_cursor(0, 3);
        assert_eq!(cursor_visual(&t, 5), (0, 0)); // col 3 -> sub 0
        t.set_cursor(0, 7);
        assert_eq!(cursor_visual(&t, 5), (0, 1)); // col 7 -> sub 1
        t.set_cursor(0, 10); // end of an exactly-2-row line
        assert_eq!(cursor_visual(&t, 5), (0, 1)); // clamps to last sub, not sub 2
    }

    #[test]
    fn a_wide_letter_is_not_parted() {
        // At 3 cells: a and one wide letter, then one wide letter and b.
        let line = "a\u{65E5}\u{65E5}b";
        let mut t = TextBuffer::new(line);
        assert_eq!(row_rows(&t, 0, 3), 2);
        for (col, sub) in [(0, 0), (1, 0), (2, 1), (3, 1), (4, 1)] {
            t.set_cursor(0, col);
            assert_eq!(cursor_visual(&t, 3), (0, sub), "column {col}");
        }
        let rows: Vec<_> = cells::rows(line, 3).collect();
        assert_eq!([0, 1, 2, 3].map(|cell| rows[0].over(cell)), [(0, 0), (1, 1), (1, 1), (1, 1)]);
        assert_eq!([0, 1, 2, 3].map(|cell| rows[1].over(cell)), [(2, 0), (2, 0), (3, 2), (4, 3)]);
    }

    /// One visual row on, and one back, said the plain way.
    fn forward(text: &TextBuffer, (row, sub): (usize, usize), tw: u16) -> Option<(usize, usize)> {
        if sub + 1 < row_rows(text, row, tw) {
            Some((row, sub + 1))
        } else {
            (row + 1 < text.line_count()).then_some((row + 1, 0))
        }
    }

    fn backward(text: &TextBuffer, (row, sub): (usize, usize), tw: u16) -> Option<(usize, usize)> {
        if sub > 0 {
            Some((row, sub - 1))
        } else {
            row.checked_sub(1).map(|above| (above, row_rows(text, above, tw) - 1))
        }
    }

    #[test]
    fn a_walk_of_many_rows_is_as_many_of_one() {
        let t = TextBuffer::new("abcdefghijkl\n\n\u{65e5}e\u{301}\u{65e5}\u{65e5}x\nxyz");
        for tw in 1..8 {
            let mut all = alloc::vec![(0, 0)];
            while let Some(p) = forward(&t, all[all.len() - 1], tw) {
                all.push(p);
            }
            for (i, p) in all.iter().enumerate() {
                assert_eq!(backward(&t, *p, tw), i.checked_sub(1).map(|i| all[i]));
                for n in 0..all.len() + 2 {
                    assert_eq!(back_n(&t, *p, n, tw), all[i.saturating_sub(n)], "{n} back from {p:?} at {tw}");
                    if let Some(q) = all.get(i + n) {
                        assert_eq!(between(&t, *p, *q, 99, tw), n, "{p:?} to {q:?} at {tw}");
                        assert_eq!(between(&t, *p, *q, 3, tw), n.min(3), "{p:?} to {q:?} at {tw}");
                    }
                }
            }
        }
        // An anchor behind the end of a line that has got shorter is on its last row.
        assert_eq!(between(&t, (0, 9), (1, 0), 9, 10), 1);
    }

    #[test]
    fn a_place_is_the_cells_before_it_on_its_row() {
        for line in ["", "abcdefghij", "a\u{65e5}e\u{301}\u{65e5}b\tc"] {
            for tw in 1..6 {
                for col in 0..12 {
                    let (sub, cell) = place(line, col, tw);
                    let row = cells::rows(line, tw as usize).nth(sub).unwrap();
                    assert_eq!(cell, cells::before(line, col) - row.cell, "{line:?} {col} at {tw}");
                }
            }
        }
    }

    #[test]
    fn forward_and_backward_walk_visual_rows() {
        // line 0: 12 chars -> 2 rows at tw 10; line 1: 3 chars -> 1 row.
        let t = TextBuffer::new("abcdefghijkl\nxyz");
        assert_eq!(forward(&t, (0, 0), 10), Some((0, 1)));
        assert_eq!(forward(&t, (0, 1), 10), Some((1, 0))); // crosses to line 1
        assert_eq!(forward(&t, (1, 0), 10), None); // end of document
        assert_eq!(backward(&t, (1, 0), 10), Some((0, 1)));
        assert_eq!(backward(&t, (0, 1), 10), Some((0, 0)));
        assert_eq!(backward(&t, (0, 0), 10), None); // start
    }

    #[test]
    fn back_n_clamps_at_start() {
        let t = TextBuffer::new("abcdefghijkl\nxyz"); // (0,0)(0,1)(1,0)
        assert_eq!(back_n(&t, (1, 0), 1, 10), (0, 1));
        assert_eq!(back_n(&t, (1, 0), 5, 10), (0, 0)); // clamps, no underflow
    }
}

// nora::cells -- where on a row the letters of a line are drawn.
//
// The text counts characters, and so do the edits, the language server and the
// debugger. The screen counts cells: a wide letter takes two, and a mark none, for it is
// drawn over the letter before it. A control character is drawn as one blank, and so is a
// mark with no letter before it. What is drawn, where the cursor stands and where a line
// is broken all come from here, so they cannot disagree.

/// A letter with the marks drawn over it.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct Letter<'a> {
    /// Its first character column, and the one behind its last mark.
    pub col: usize,
    pub end: usize,
    /// The cells before it, and its own.
    pub cell: usize,
    pub width: usize,
    /// What is drawn.
    pub text: &'a str,
}

/// One row of a line that is broken to a width.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct Row<'a> {
    /// Its first character column, and the one behind its last.
    pub col: usize,
    pub end: usize,
    /// The cells of the line before it.
    pub cell: usize,
    pub text: &'a str,
}

fn joins(ch: char) -> bool {
    !ch.is_control() && textnav::joins(ch)
}

/// The letters of `line`, in order.
pub fn letters(line: &str) -> impl Iterator<Item = Letter<'_>> {
    let mut chars = line.char_indices().peekable();
    let (mut col, mut cell) = (0, 0);
    core::iter::from_fn(move || {
        let (at, ch) = chars.next()?;
        let (first, mut to) = (col, at + ch.len_utf8());
        col += 1;
        while let Some((i, mark)) = chars.next_if(|(_, c)| joins(*c)) {
            to = i + mark.len_utf8();
            col += 1;
        }
        let blank = ch.is_control() || joins(ch);
        let width = if blank { 1 } else { vt::char_width(ch) };
        cell += width;
        let text = if blank { " " } else { &line[at..to] };
        Some(Letter {
            col: first,
            end: col,
            cell: cell - width,
            width,
            text,
        })
    })
}

/// The cells that `line` takes.
pub fn count(line: &str) -> usize {
    before(line, usize::MAX)
}

/// The cells before the letter that the character at `col` is part of: where the
/// cursor stands on it. Behind the last one, all of the line's.
pub fn before(line: &str, col: usize) -> usize {
    if line.is_ascii() {
        return col.min(line.len());
    }
    let mut cells = 0;
    for l in letters(line) {
        if col < l.end {
            return l.cell;
        }
        cells = l.cell + l.width;
    }
    cells
}

/// The cells of the letter that the character at `col` is part of; one behind the last,
/// where the cursor stands.
pub fn width_at(line: &str, col: usize) -> usize {
    if line.is_ascii() {
        return 1;
    }
    letters(line).find(|l| col < l.end).map_or(1, |l| l.width)
}

/// The column of the letter that is drawn over `cell`; behind the last one, the
/// line's length.
pub fn at(line: &str, cell: usize) -> usize {
    if line.is_ascii() {
        return cell.min(line.len());
    }
    let mut len = 0;
    for l in letters(line) {
        if cell < l.cell + l.width {
            return l.col;
        }
        len = l.end;
    }
    len
}

/// The rows of `line` at a width of `width` cells (at least one). A wide letter is
/// never parted: with one cell left it begins the next row. An empty line has one row.
pub fn rows(line: &str, width: usize) -> impl Iterator<Item = Row<'_>> {
    let mut ahead = letters(line).peekable();
    let (mut rest, mut col, mut cell, mut done) = (line, 0, 0, false);
    core::iter::from_fn(move || {
        if done {
            return None;
        }
        let (mut end, mut next) = (col, cell);
        while let Some(l) = ahead.next_if(|l| l.cell == cell || l.cell + l.width <= cell + width) {
            (end, next) = (l.end, l.cell + l.width);
        }
        let cut = rest
            .char_indices()
            .nth(end - col)
            .map_or(rest.len(), |(i, _)| i);
        let row = Row {
            col,
            end,
            cell,
            text: &rest[..cut],
        };
        rest = &rest[cut..];
        (col, cell, done) = (end, next, ahead.peek().is_none());
        Some(row)
    })
}

#[cfg(test)]
mod tests {
    use super::*;
    use alloc::string::String;
    use alloc::vec::Vec;

    /// Every line of up to four of these: plain, wide, a mark, a tab, a NUL, two marks.
    fn lines() -> Vec<String> {
        let parts = ["a", "\u{65E5}", "\u{301}", "\t", "\0", "e\u{301}\u{323}"];
        let mut all: Vec<String> = alloc::vec![String::new()];
        let mut from = 0;
        for _ in 0..4 {
            let to = all.len();
            for i in from..to {
                for p in parts {
                    all.push(alloc::format!("{}{}", all[i], p));
                }
            }
            from = to;
        }
        all
    }

    #[test]
    fn a_letter_takes_the_cells_that_the_screen_gives_it() {
        let l: Vec<_> = letters("a\u{65E5}e\u{301}\tb")
            .map(|l| (l.col, l.end, l.cell, l.width, l.text))
            .collect();
        assert_eq!(
            l,
            [
                (0, 1, 0, 1, "a"),
                (1, 2, 1, 2, "\u{65E5}"),
                (2, 4, 3, 1, "e\u{301}"),
                (4, 5, 4, 1, " "),
                (5, 6, 5, 1, "b")
            ]
        );
        // A mark with nothing before it has a place all the same: the cursor can stand on it.
        assert_eq!(
            letters("\u{301}a")
                .map(|l| (l.cell, l.width, l.text))
                .collect::<Vec<_>>(),
            [(0, 1, " "), (1, 1, "a")]
        );
    }

    #[test]
    fn a_column_and_its_cell_say_the_same() {
        for line in lines() {
            let len = line.chars().count();
            let mut last = 0;
            for l in letters(&line) {
                assert_eq!((l.col, l.width > 0), (last, true), "{line:?}");
                last = l.end;
                for col in l.col..l.end {
                    assert_eq!(before(&line, col), l.cell, "{line:?} {col}");
                }
                for cell in l.cell..l.cell + l.width {
                    assert_eq!(at(&line, cell), l.col, "{line:?} {cell}");
                }
            }
            assert_eq!(last, len);
            let all: usize = letters(&line).map(|l| l.width).sum();
            assert_eq!(
                (
                    count(&line),
                    before(&line, len),
                    at(&line, all),
                    at(&line, all + 9)
                ),
                (all, all, len, len),
                "{line:?}"
            );
        }
    }

    #[test]
    fn the_rows_of_a_line_hold_all_of_it_and_part_no_letter() {
        for line in lines() {
            for width in 1..6 {
                let rows: Vec<_> = rows(&line, width).take(99).collect();
                assert_eq!(rows.iter().map(|r| r.text).collect::<String>(), line);
                let mut col = 0;
                for (i, r) in rows.iter().enumerate() {
                    assert_eq!(
                        (r.col, r.end - r.col),
                        (col, r.text.chars().count()),
                        "{line:?} {width}"
                    );
                    assert_eq!(r.cell, before(&line, r.col), "{line:?} {width}");
                    let cells = before(&line, r.end) - r.cell;
                    let one = letters(&line).any(|l| (l.col, l.end) == (r.col, r.end));
                    assert!(cells <= width || one, "{line:?} {width}");
                    // The next letter had no room here.
                    if let Some(n) = rows.get(i + 1) {
                        let next = letters(&line)
                            .find(|l| l.col == n.col)
                            .expect("a letter begins each row");
                        assert!(cells + next.width > width, "{line:?} {width}");
                    }
                    col = r.end;
                }
                assert_eq!(col, line.chars().count());
            }
        }
    }
}

// nora::cells -- where on a row the letters of a line are drawn.
//
// The text counts characters, and so do the edits, the language server and the
// debugger. The screen counts cells: a wide letter takes two, and a mark none, for it is
// drawn over the letter before it. A control character is drawn as one blank, and so is a
// mark with no letter before it. What is drawn, where the cursor stands and where a line
// is broken all come from here, so they cannot disagree.

use alloc::string::String;

/// A letter with the marks drawn over it.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct Letter<'a> {
    /// Its first character column, and the one behind its last mark.
    pub col: usize,
    pub end: usize,
    /// Where it begins in the line's bytes.
    pub byte: usize,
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
    /// Nothing of the line is behind it.
    pub last: bool,
}

impl Row<'_> {
    /// The letter that is drawn over `cell` of the row: its column, and its first cell. A row that
    /// is shorter ends in its last letter, and the line's last row in the place behind that one.
    pub fn over(&self, cell: usize) -> (usize, usize) {
        if self.text.is_ascii() {
            let at = cell.min(self.text.len().saturating_sub(usize::from(!self.last)));
            return (self.col + at, at);
        }
        let (mut on, mut behind) = ((self.col, 0), 0);
        for l in letters(self.text) {
            on = (self.col + l.col, l.cell);
            behind = l.cell + l.width;
            if cell < behind {
                return on;
            }
        }
        if self.last {
            (self.end, behind)
        } else {
            on
        }
    }
}

fn joins(ch: char) -> bool {
    !ch.is_control() && textnav::joins(ch)
}

#[cfg(test)]
std::thread_local! {
    /// The characters that this thread has walked, for the tests that say what a line costs.
    pub static WALKED: core::cell::Cell<usize> = const { core::cell::Cell::new(0) };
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
        #[cfg(test)]
        WALKED.set(WALKED.get() + col - first);
        let blank = ch.is_control() || joins(ch);
        let width = if blank { 1 } else { vt::char_width(ch) };
        cell += width;
        let text = if blank { " " } else { &line[at..to] };
        Some(Letter {
            col: first,
            end: col,
            byte: at,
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
/// A row costs its own letters, whatever stands before it.
pub fn rows(line: &str, width: usize) -> Rows<'_> {
    Rows {
        rest: line,
        plain: line.is_ascii(),
        width: width.max(1),
        col: 0,
        cell: 0,
        done: false,
    }
}

pub struct Rows<'a> {
    rest: &'a str,
    plain: bool,
    width: usize,
    col: usize,
    cell: usize,
    done: bool,
}

impl<'a> Iterator for Rows<'a> {
    type Item = Row<'a>;

    fn next(&mut self) -> Option<Row<'a>> {
        if self.done {
            return None;
        }
        let mut cut = self.rest.len();
        let (mut chars, mut cells) = (0, 0);
        if self.plain {
            cut = cut.min(self.width);
            (chars, cells) = (cut, cut);
        } else {
            for l in letters(self.rest) {
                if l.cell > 0 && l.cell + l.width > self.width {
                    cut = l.byte;
                    break;
                }
                (chars, cells) = (l.end, l.cell + l.width);
            }
        }
        let (text, rest) = self.rest.split_at(cut);
        let row = Row {
            col: self.col,
            end: self.col + chars,
            cell: self.cell,
            text,
            last: rest.is_empty(),
        };
        self.rest = rest;
        self.col += chars;
        self.cell += cells;
        self.done = row.last;
        Some(row)
    }

    /// Where a character is a cell the rows before it are not walked.
    fn nth(&mut self, n: usize) -> Option<Row<'a>> {
        if !self.plain {
            for _ in 0..n {
                self.next()?;
            }
            return self.next();
        }
        let before = n.saturating_mul(self.width);
        if n > 0 && before >= self.rest.len() {
            self.done = true;
            return None;
        }
        self.rest = &self.rest[before..];
        self.col += before;
        self.cell += before;
        self.next()
    }
}

/// `s` with its tabs as blanks: for a text that is not the buffer's, where a tab is
/// room and nobody edits it.
pub fn untabbed(s: &str) -> String {
    s.replace('\t', "    ")
}

/// `s` on one row: its line breaks, and the tabs that another program sets its lines in with,
/// are one blank each time.
pub fn one_line(s: &str) -> String {
    let breaks = ['\n', '\r', '\t'];
    if !s.contains(breaks) {
        return String::from(s);
    }
    let mut row = String::new();
    for part in s
        .split(breaks)
        .map(|p| p.trim_matches(' '))
        .filter(|p| !p.is_empty())
    {
        if !row.is_empty() {
            row.push(' ');
        }
        row.push_str(part);
    }
    row
}

/// A file's name in a line for the console, outside the screen that nora draws: a control
/// character in it would drive the terminal.
pub fn printable(name: &str) -> String {
    name.chars()
        .map(|c| if c.is_control() { '?' } else { c })
        .collect()
}

#[cfg(test)]
mod tests {
    use super::*;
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
    fn a_row_that_is_gone_to_is_the_one_that_is_walked_to() {
        for line in lines()
            .iter()
            .map(String::as_str)
            .chain(["abcdefg", "abcdef", "a"])
        {
            for width in 1..5 {
                let all: Vec<_> = rows(line, width).take(99).collect();
                let text: String = all.iter().map(|r| r.text).collect();
                assert_eq!(text, line);
                for n in 0..all.len() + 2 {
                    let mut it = rows(line, width);
                    assert_eq!(
                        it.nth(n),
                        all.get(n).copied(),
                        "{line:?} at {width}, row {n}"
                    );
                    assert_eq!(
                        it.next(),
                        all.get(n + 1).copied(),
                        "{line:?} at {width}, behind row {n}"
                    );
                }
            }
        }
    }

    #[test]
    fn a_printed_name_holds_no_control_character() {
        assert_eq!(
            printable("a\u{1b}[2J\u{9b}\n\u{65e5}e\u{301}"),
            "a?[2J??\u{65e5}e\u{301}"
        );
    }

    #[test]
    fn a_message_is_one_line() {
        assert_eq!(one_line("a\n\t\tb \r\n c\td  e\n"), "a b c d  e");
        assert_eq!(one_line("  a  b "), "  a  b ");
    }

    #[test]
    fn a_tab_of_another_programs_text_is_room() {
        assert_eq!(
            untabbed("type T struct {\n\tA int\n}"),
            "type T struct {\n    A int\n}"
        );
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

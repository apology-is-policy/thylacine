#![no_std]
// textnav -- the word rules nora and halcyond's transcript share.
//
// A small word (`w` `b` `e`) is a maximal run of one class: alphanumeric or
// `_`, or anything else that is not blank. A long word (`W`) is a maximal run
// of non-blanks. A line's end is a blank, so no word spans two lines.
//
// A character that takes no place of its own (a combining accent) is drawn over
// the one before it. The two are one GROUP, of the first one's class.

/// A position: (row, column), the column counting characters in
/// `[0, len(row)]`; `len(row)` is the place after the last character.
pub type Pos = (usize, usize);

/// A text, read a line at a time by character column.
pub trait Lines {
    /// How many lines there are.
    fn rows(&self) -> usize;
    /// How many characters line `row` holds; 0 past the last line.
    fn len(&self, row: usize) -> usize;
    /// The character at `(row, col)`, `None` at the line's end and beyond,
    /// `REST` where there is a column and no character for it.
    fn at(&self, row: usize, col: usize) -> Option<char>;
    /// The first column of the group that `(row, col)` is in, and with `last` the last
    /// one. A text whose `at` walks the line has a way of its own: a group can be as long
    /// as the line.
    fn group_edge(&self, row: usize, mut col: usize, last: bool) -> usize {
        if last {
            while self.at(row, col + 1).is_some_and(joins) {
                col += 1;
            }
        } else {
            while col > 0 && self.at(row, col).is_some_and(joins) {
                col -= 1;
            }
        }
        col
    }
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum Class {
    Word,
    Punct,
    Space,
}

/// The first column of the group at `p`: where a caret in it stands.
pub fn group_start<L: Lines + ?Sized>(l: &L, (r, c): Pos) -> Pos {
    (r, l.group_edge(r, c, false))
}

/// The last column of the group at `p`: where a selection that holds it ends.
pub fn group_end<L: Lines + ?Sized>(l: &L, (r, c): Pos) -> Pos {
    (r, l.group_edge(r, c, true))
}

/// What `Lines::at` says of a column with no character of its own, as the
/// second one of a wide glyph in a terminal: it belongs to the one before it.
pub const REST: char = '\0';

pub fn joins(ch: char) -> bool {
    vt::char_width(ch) == 0
}

fn class<L: Lines + ?Sized>(l: &L, p: Pos) -> Class {
    let (r, c) = group_start(l, p);
    match l.at(r, c) {
        Some(ch) if ch.is_whitespace() => Class::Space,
        Some(ch) if ch.is_alphanumeric() || ch == '_' => Class::Word,
        Some(_) => Class::Punct,
        None => Class::Space,
    }
}

/// The class at `q`, one position on from `p` or back from it, where `k` is
/// `p`'s. A group is of one class, so none is read from its start again for
/// each character in it: text can be one group for as long as a line may be.
fn class_beside<L: Lines + ?Sized>(l: &L, p: Pos, k: Class, q: Pos) -> Class {
    let later = p.max(q);
    if p.0 == q.0 && l.at(later.0, later.1).is_some_and(joins) {
        k
    } else {
        class(l, q)
    }
}

/// Whether `cur` goes on with the run `start` began.
fn in_run(cur: Class, start: Class, long: bool) -> bool {
    cur != Class::Space && (long || cur == start)
}

/// The position after `p`: the next character, the next line's start from a
/// line's end, `None` at the end of the text.
pub fn next_pos<L: Lines + ?Sized>(l: &L, (r, c): Pos) -> Option<Pos> {
    if c < l.len(r) {
        Some((r, c + 1))
    } else if r + 1 < l.rows() {
        Some((r + 1, 0))
    } else {
        None
    }
}

/// The position before `p`: the previous character, the previous line's end
/// from a line's start, `None` at the start of the text.
pub fn prev_pos<L: Lines + ?Sized>(l: &L, (r, c): Pos) -> Option<Pos> {
    if c > 0 {
        Some((r, c - 1))
    } else if r > 0 {
        Some((r - 1, l.len(r - 1)))
    } else {
        None
    }
}

/// `w`, or `W` when `long`: the start of the next word, or the end of the text.
pub fn word_forward<L: Lines + ?Sized>(l: &L, from: Pos, long: bool) -> Pos {
    let start = class(l, from);
    let at = walk(l, (from, start), next_pos, |k| in_run(k, start, long));
    walk(l, at, next_pos, |k| k == Class::Space).0
}

/// `e`: the last character of the next word; the end of the text when there is
/// none.
pub fn word_end<L: Lines + ?Sized>(l: &L, from: Pos) -> Pos {
    match next_pos(l, from) {
        Some(p) => run_edge(l, p, next_pos),
        None => from,
    }
}

/// `b`: the start of this word, or of the previous one from its first
/// character; the start of the text when there is none.
pub fn word_back<L: Lines + ?Sized>(l: &L, from: Pos) -> Pos {
    match prev_pos(l, from) {
        Some(p) => run_edge(l, p, prev_pos),
        None => from,
    }
}

/// The run of one class around `at` on its own line, both ends inclusive; a
/// run of blanks counts, and a position past the end means the last character.
/// `None` on an empty line.
pub fn word_span<L: Lines + ?Sized>(l: &L, (r, c): Pos) -> Option<(Pos, Pos)> {
    let last = l.len(r).checked_sub(1)?;
    let c = c.min(last);
    let here = class(l, (r, c));
    let (mut lo, mut hi) = (c, c);
    while lo > 0 && class_beside(l, (r, lo), here, (r, lo - 1)) == here {
        lo -= 1;
    }
    while hi < last && class_beside(l, (r, hi), here, (r, hi + 1)) == here {
        hi += 1;
    }
    Some(((r, lo), (r, hi)))
}

/// From `p`, of class `k`, one `step` at a time while the class passes `go`.
fn walk<L: Lines + ?Sized>(
    l: &L,
    (mut p, mut k): (Pos, Class),
    step: fn(&L, Pos) -> Option<Pos>,
    go: impl Fn(Class) -> bool,
) -> (Pos, Class) {
    while go(k) {
        match step(l, p) {
            Some(n) => (p, k) = (n, class_beside(l, p, k, n)),
            None => break,
        }
    }
    (p, k)
}

/// Past any blanks, then to the far end of the run found there.
fn run_edge<L: Lines + ?Sized>(l: &L, p: Pos, step: fn(&L, Pos) -> Option<Pos>) -> Pos {
    let (mut p, run) = walk(l, (p, class(l, p)), step, |k| k == Class::Space);
    while let Some(n) = step(l, p) {
        if !in_run(class_beside(l, p, run, n), run, false) {
            break;
        }
        p = n;
    }
    p
}

#[cfg(test)]
mod tests {
    extern crate std;
    use super::*;
    use std::string::String;
    use std::vec::Vec;

    struct Text(Vec<Vec<char>>);

    impl Text {
        fn new(s: &str) -> Text {
            Text(s.split('\n').map(|l| l.chars().collect()).collect())
        }

        /// `p` as an index into the text with its line breaks.
        fn flat(&self, (r, c): Pos) -> usize {
            self.0[..r].iter().map(|l| l.len() + 1).sum::<usize>() + c
        }

        fn unflat(&self, mut i: usize) -> Pos {
            for (r, l) in self.0.iter().enumerate() {
                if i <= l.len() {
                    return (r, i);
                }
                i -= l.len() + 1;
            }
            panic!("past the end");
        }
    }

    impl Lines for Text {
        fn rows(&self) -> usize {
            self.0.len()
        }
        fn len(&self, row: usize) -> usize {
            self.0.get(row).map_or(0, Vec::len)
        }
        fn at(&self, row: usize, col: usize) -> Option<char> {
            self.0.get(row)?.get(col).copied()
        }
    }

    /// Every text of up to six characters over one of each class, an accent
    /// and a line break, from every position, against the rules said another
    /// way: over one flat string, a word starts where a non-blank follows
    /// another class and ends where one is followed by another class. An
    /// accent is of the class before it on its line.
    #[test]
    fn every_short_text_agrees_with_the_definition() {
        let mut texts = 0;
        let mut spans = 0;
        for n in 0..=6u32 {
            for code in 0..5usize.pow(n) {
                let s: String = (0..n).map(|i| ['a', '.', ' ', '\n', '\u{301}'][code / 5usize.pow(i) % 5]).collect();
                let t = Text::new(&s);
                let mut k: Vec<i32> = Vec::new();
                let mut starts_line = true;
                for c in s.chars() {
                    k.push(match c {
                        'a' => 1,
                        '.' => 2,
                        '\u{301}' if starts_line => 2,
                        '\u{301}' => k[k.len() - 1],
                        _ => 0,
                    });
                    starts_line = c == '\n';
                }
                let n = k.len();
                let starts = |q: usize, long: bool| {
                    k[q] != 0 && (q == 0 || if long { k[q - 1] == 0 } else { k[q - 1] != k[q] })
                };
                let ends = |q: usize| k[q] != 0 && (q + 1 == n || k[q + 1] != k[q]);
                for i in 0..=n {
                    let p = t.unflat(i);
                    let next = |f: &dyn Fn(usize) -> bool| (i + 1..n).find(|&q| f(q)).unwrap_or(n);
                    assert_eq!(t.flat(word_forward(&t, p, false)), next(&|q| starts(q, false)), "w {s:?} {i}");
                    assert_eq!(t.flat(word_forward(&t, p, true)), next(&|q| starts(q, true)), "W {s:?} {i}");
                    assert_eq!(t.flat(word_end(&t, p)), next(&ends), "e {s:?} {i}");
                    let back = (0..i).rev().find(|&q| starts(q, false)).unwrap_or(0);
                    assert_eq!(t.flat(word_back(&t, p)), back, "b {s:?} {i}");
                    let line = &t.0[p.0];
                    let span = word_span(&t, p);
                    assert_eq!(span.is_none(), line.is_empty(), "span {s:?} {i}");
                    if let Some((lo, hi)) = span {
                        spans += 1;
                        let c = p.1.min(line.len() - 1);
                        let kind = |c: usize| k[t.flat((p.0, c))];
                        assert_eq!((lo.0, hi.0), (p.0, p.0));
                        assert!(lo.1 <= c && c <= hi.1, "span {s:?} {i}");
                        let run = kind(c);
                        assert!((lo.1..=hi.1).all(|x| kind(x) == run), "span {s:?} {i}");
                        assert!(lo.1 == 0 || kind(lo.1 - 1) != run, "span {s:?} {i}");
                        assert!(hi.1 + 1 == line.len() || kind(hi.1 + 1) != run, "span {s:?} {i}");
                    }
                    assert_eq!(next_pos(&t, p).map(|q| t.flat(q)), (i < n).then_some(i + 1));
                    assert_eq!(prev_pos(&t, p).map(|q| t.flat(q)), i.checked_sub(1));
                }
                texts += 1;
            }
        }
        assert_eq!(texts, 19531);
        assert!(spans > 0);
    }

    /// What a word costs is read once or a few times, whatever it is made of:
    /// one letter may carry as many accents as a line holds.
    #[test]
    fn no_text_is_read_over_and_over() {
        struct Counted(Text, core::cell::Cell<usize>);
        impl Lines for Counted {
            fn rows(&self) -> usize {
                self.0.rows()
            }
            fn len(&self, row: usize) -> usize {
                self.0.len(row)
            }
            fn at(&self, row: usize, col: usize) -> Option<char> {
                self.1.set(self.1.get() + 1);
                self.0.at(row, col)
            }
        }
        const N: usize = 1000;
        for run in ["\u{301}", "a", ".", " ", " \u{301}"] {
            let t = Counted(Text::new(&std::format!("b{} c", run.repeat(N))), Default::default());
            let end = t.len(0);
            for (what, walked) in [
                ("w", word_forward(&t, (0, 0), false)),
                ("W", word_forward(&t, (0, 0), true)),
                ("e", word_end(&t, (0, 0))),
                ("b", word_back(&t, (0, end - 2))),
                ("the word at its end", word_span(&t, (0, end - 3)).unwrap().0),
                ("the word at its start", word_span(&t, (0, 1)).unwrap().1),
            ] {
                let reads = t.1.take();
                assert!(reads < 40 * N, "{what} over {run:?} led to {walked:?} by {reads} reads");
            }
        }
    }

    #[test]
    fn letters_digits_and_underscores_of_any_script_are_one_word() {
        let t = Text::new("n\u{00FA}mero_7 \u{65E5}\u{672C}\u{8A9E}, \u{03B1}\u{03B2}");
        assert_eq!(word_forward(&t, (0, 0), false), (0, 9));
        assert_eq!(word_end(&t, (0, 0)), (0, 7));
        assert_eq!(word_span(&t, (0, 10)), Some(((0, 9), (0, 11))));
        assert_eq!(word_forward(&t, (0, 9), false), (0, 12), "the comma is its own word");
        assert_eq!(word_forward(&t, (0, 9), true), (0, 14), "and part of a long one");
    }

    #[test]
    fn an_accent_drawn_over_a_letter_is_part_of_its_word() {
        // "cafe" + acute + "s," then a dash carrying two marks, then a word.
        let t = Text::new("cafe\u{301}s, -\u{301}\u{302} x");
        assert_eq!(word_forward(&t, (0, 0), false), (0, 6), "the comma, not the accent");
        assert_eq!(word_end(&t, (0, 0)), (0, 5));
        assert_eq!(word_back(&t, (0, 6)), (0, 0));
        assert_eq!(word_span(&t, (0, 4)), Some(((0, 0), (0, 5))), "from the accent itself");
        assert_eq!(word_span(&t, (0, 9)), Some(((0, 8), (0, 10))));
    }

    #[test]
    fn a_group_is_a_character_and_what_is_drawn_over_it() {
        let t = Text::new("ae\u{301}\u{302}b\n\u{301}c\ne\u{301}");
        let starts: Vec<usize> = (0..=5).map(|c| group_start(&t, (0, c)).1).collect();
        assert_eq!(starts, [0, 1, 1, 1, 4, 5]);
        let ends: Vec<usize> = (0..=5).map(|c| group_end(&t, (0, c)).1).collect();
        assert_eq!(ends, [0, 3, 3, 3, 4, 5]);
        assert_eq!(group_start(&t, (1, 0)), (1, 0), "nothing before it on its line");
        assert_eq!(group_end(&t, (1, 0)), (1, 0));
        assert_eq!((group_start(&t, (2, 1)), group_end(&t, (2, 0))), ((2, 0), (2, 1)));
    }

    #[test]
    fn every_kind_of_blank_parts_words() {
        for blank in ['\t', '\r', '\u{A0}', '\u{3000}'] {
            let t = Text(std::vec![std::vec!['a', blank, 'b']]);
            assert_eq!(word_forward(&t, (0, 0), true), (0, 2), "{blank:?}");
        }
    }

    #[test]
    fn a_position_outside_the_text_is_answered_not_followed() {
        let t = Text::new("ab");
        assert_eq!(next_pos(&t, (5, 0)), None);
        assert_eq!(word_forward(&t, (5, 0), false), (5, 0));
        assert_eq!(word_span(&t, (5, 0)), None);
        assert_eq!(word_span(&t, (0, 99)), Some(((0, 0), (0, 1))));
    }
}

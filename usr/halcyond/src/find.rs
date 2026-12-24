// halcyond::find -- a literal search of rows of text, run in slices
// (docs/HALCYON-INTERACTION-TRANSCRIPT.md section 7).
//
// Knuth-Morris-Pratt, because a slice has to end anywhere: what a scan knows
// between two characters is one number, and it never reads a character twice,
// whatever the text and the pattern are. A backward scan is the same over the
// row and the pattern reversed.

use alloc::vec::Vec;

use textnav::{group_end, group_start, Lines, Pos};

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Step {
    /// The slice is used up.
    More,
    Found { at: Pos, wrapped: bool },
    Nothing,
}

pub struct Scan {
    /// In the direction of the scan, as is `fail`: for each prefix, the
    /// length of the longest other prefix it ends with.
    pat: Vec<char>,
    fail: Vec<usize>,
    back: bool,
    /// The row the scan began on, and ends on once it has wrapped.
    from: usize,
    /// The row being read, and the column between what is read and what is
    /// not.
    at: Pos,
    matched: usize,
    wrapped: bool,
}

impl Scan {
    /// The nearest match of `pat` (not empty) that starts after the character
    /// at `from`, or before it with `back`; past the end of the text, the
    /// first from the other end.
    pub fn new<L: Lines + ?Sized>(l: &L, pat: &str, from: Pos, back: bool) -> Scan {
        let mut pat: Vec<char> = pat.chars().collect();
        if back {
            pat.reverse();
        }
        let mut fail = Vec::with_capacity(pat.len());
        let mut k = 0;
        for i in 0..pat.len() {
            if i > 0 {
                k = extend(&pat, &fail, k, pat[i]);
            }
            fail.push(k);
        }
        let mut s = Scan { pat, fail, back, from: 0, at: (0, 0), matched: 0, wrapped: false };
        s.again(l, from);
        s
    }

    /// Look for the next one from `from`.
    pub fn again<L: Lines + ?Sized>(&mut self, l: &L, from: Pos) {
        self.from = from.0.min(l.rows().saturating_sub(1));
        // The caret stops at the start of a group only, so a match further
        // into its own is not a place to go to.
        let col = if self.back {
            (group_start(l, (self.from, from.1)).1 + self.pat.len()).saturating_sub(1)
        } else {
            group_end(l, (self.from, from.1)).1 + 1
        };
        self.at = (self.from, col);
        self.matched = 0;
        self.wrapped = false;
    }

    /// Go on for at most `left` characters and row ends, and count them off.
    pub fn run<L: Lines + ?Sized>(&mut self, l: &L, left: &mut usize) -> Step {
        while *left > 0 {
            *left -= 1;
            let (row, col) = self.at;
            let next = if self.back {
                // A new row is entered from past its end.
                let col = col.min(l.len(row));
                col.checked_sub(1).and_then(|c| Some((l.at(row, c)?, c, c)))
            } else {
                l.at(row, col).map(|ch| (ch, col + 1, (col + 1).saturating_sub(self.pat.len())))
            };
            let Some((ch, col, start)) = next else {
                if !self.next_row(l.rows()) {
                    return Step::Nothing;
                }
                continue;
            };
            self.at.1 = col;
            self.matched = extend(&self.pat, &self.fail, self.matched, ch);
            if self.matched == self.pat.len() {
                return Step::Found { at: (row, start), wrapped: self.wrapped };
            }
        }
        Step::More
    }

    /// The row after this one, the first again after the last; false when
    /// that has been all of them.
    fn next_row(&mut self, rows: usize) -> bool {
        let row = self.at.0;
        let edge = if self.back { 0 } else { rows.saturating_sub(1) };
        let row = if self.wrapped && row == self.from {
            return false;
        } else if row == edge {
            self.wrapped = true;
            rows.saturating_sub(1) - edge
        } else if self.back {
            row - 1
        } else {
            row + 1
        };
        self.at = (row, if self.back { usize::MAX } else { 0 });
        self.matched = 0;
        true
    }
}

/// The length of the longest prefix of `pat` that ends in `ch`, after one of
/// length `k` that did not go on for all of it.
fn extend(pat: &[char], fail: &[usize], mut k: usize, ch: char) -> usize {
    while k > 0 && pat[k] != ch {
        k = fail[k - 1];
    }
    k + usize::from(pat[k] == ch)
}

#[cfg(test)]
mod tests {
    use super::*;
    use alloc::string::String;

    struct Rows(Vec<Vec<char>>);

    impl Lines for Rows {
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

    fn rows(s: &str) -> Rows {
        Rows(s.split('\n').map(|r| r.chars().collect()).collect())
    }

    /// Every match, by looking at every place.
    fn all(l: &Rows, pat: &[char]) -> Vec<Pos> {
        let starts = |r: &Vec<char>| (0..r.len()).filter(|&c| r[c..].starts_with(pat)).collect::<Vec<_>>();
        l.0.iter().enumerate().flat_map(|(r, t)| starts(t).into_iter().map(move |c| (r, c))).collect()
    }

    fn wanted(l: &Rows, pat: &[char], from: Pos, back: bool) -> Step {
        let all = all(l, pat);
        let (near, far) = if back {
            let from = group_start(l, from);
            (all.iter().rev().find(|&&p| p < from), all.last())
        } else {
            let from = group_end(l, from);
            (all.iter().find(|&&p| p > from), all.first())
        };
        match (near, far) {
            (Some(&at), _) => Step::Found { at, wrapped: false },
            (None, Some(&at)) => Step::Found { at, wrapped: true },
            _ => Step::Nothing,
        }
    }

    /// The scan's answer in slices of `n`, and how many it took.
    fn sliced(l: &Rows, pat: &str, from: Pos, back: bool, n: usize) -> (Step, usize) {
        let mut s = Scan::new(l, pat, from, back);
        let mut slices = 1;
        loop {
            match s.run(l, &mut n.clone()) {
                Step::More => slices += 1,
                done => return (done, slices),
            }
        }
    }

    #[test]
    fn every_short_text_agrees_with_looking_everywhere() {
        // An accent is what a caret cannot stop on.
        let signs = ['a', 'b', '\u{301}', '\n'];
        let texts = |n: u32| {
            (0..signs.len().pow(n)).map(move |mut i| {
                let mut s = String::new();
                for _ in 0..n {
                    s.push(signs[i % signs.len()]);
                    i /= signs.len();
                }
                s
            })
        };
        let pats: Vec<String> = (1..=3).flat_map(texts).filter(|p| !p.contains('\n')).collect();
        for text in (0..=4).flat_map(texts) {
            let l = rows(&text);
            for pat in &pats {
                let chars: Vec<char> = pat.chars().collect();
                for r in 0..l.rows() {
                    for from in (0..=l.len(r)).map(|c| (r, c)) {
                        for back in [false, true] {
                            let want = wanted(&l, &chars, from, back);
                            let got = sliced(&l, pat, from, back, 2).0;
                            assert_eq!(got, want, "{pat:?} in {text:?} from {from:?}, back {back}");
                        }
                    }
                }
            }
        }
    }

    #[test]
    fn a_pattern_that_repeats_itself_is_not_missed() {
        let words = |n: u32| (0..1u32 << n).map(move |i| (0..n).map(|b| if i >> b & 1 == 0 { 'a' } else { 'b' }).collect::<String>());
        let pats: Vec<String> = (4..=5).flat_map(words).collect();
        for text in words(9) {
            let l = rows(&text);
            for pat in &pats {
                let chars: Vec<char> = pat.chars().collect();
                for (from, back) in [((0, 0), false), ((0, 9), true)] {
                    assert_eq!(sliced(&l, pat, from, back, 4).0, wanted(&l, &chars, from, back), "{pat} in {text}, back {back}");
                }
            }
        }
    }

    #[test]
    fn a_scan_reads_no_character_more_than_twice() {
        // Once around, with the row it began on read again at the end.
        let l = rows(&["aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaab"; 20].join("\n"));
        let chars = l.0.iter().map(|r| r.len() + 1).sum::<usize>();
        for back in [false, true] {
            for pat in ["aaaaaaaaaaaaaaaaaaaaaaaaaaaaaac", "caaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"] {
                let (step, slices) = sliced(&l, pat, (10, 5), back, 1);
                assert_eq!(step, Step::Nothing);
                assert!(slices <= chars + 41, "{slices} for {chars}");
            }
        }
    }

    #[test]
    fn the_slices_do_not_change_the_answer() {
        let l = rows("abaabab\n\nabab\ncab");
        for n in [1, 2, 3, 5, 7, 100] {
            assert_eq!(sliced(&l, "abab", (0, 3), false, n).0, Step::Found { at: (2, 0), wrapped: false });
            assert_eq!(sliced(&l, "abab", (0, 3), true, n).0, Step::Found { at: (2, 0), wrapped: true });
            assert_eq!(sliced(&l, "cab", (3, 0), false, n).0, Step::Found { at: (3, 0), wrapped: true });
            assert_eq!(sliced(&l, "x", (3, 0), true, n).0, Step::Nothing);
        }
    }

    #[test]
    fn a_scan_sent_on_is_a_new_one() {
        let l = rows("abaab\nab\n\nbab");
        for back in [false, true] {
            let mut s = Scan::new(&l, "ab", (0, 0), back);
            let mut from = (0, 0);
            for _ in 0..9 {
                let want = sliced(&l, "ab", from, back, 9).0;
                assert_eq!(s.run(&l, &mut 99), want);
                let Step::Found { at, .. } = want else { panic!("{from:?}") };
                s.again(&l, at);
                from = at;
            }
        }
    }

    #[test]
    fn rows_that_go_while_a_scan_runs_are_empty_rows() {
        let mut l = rows("abc\nabc\nabc");
        for back in [false, true] {
            let mut s = Scan::new(&l, "abc", (1, 0), back);
            assert_eq!(s.run(&l, &mut 2), Step::More);
            for r in 0..3 {
                l.0[r].clear();
            }
            assert_eq!(s.run(&l, &mut 100), Step::Nothing);
            l = rows("abc\nabc\nabc");
        }
        let none = Rows(Vec::new());
        assert_eq!(Scan::new(&none, "a", (0, 0), false).run(&none, &mut 9), Step::Nothing);
        assert_eq!(Scan::new(&none, "a", (3, 3), true).run(&none, &mut 9), Step::Nothing);
    }
}

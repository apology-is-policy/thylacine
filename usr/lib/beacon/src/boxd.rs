//! Box-drawing furniture for listings (ls -l; future stat). Borders are built
//! to an EXACT visible width so the box aligns over multi-byte names and the
//! zero-width SGR color spans the caller injects (compute width on PLAIN text,
//! color at emit). U+2500 block; the QEMU serial host TTY + Aurora render it.
//!
//! A box is `total` visible columns wide on every line:
//!   top:     ┌─ {title} ─..─ {right} ─┐   (title left, right right-aligned)
//!   content: │ {plain or colored content}{pad} │
//!   bottom:  └─ {label} ─..─┘            (label left)
//! The caller sizes `total` to fit the widest content row + the title + the
//! label (see `fit`), then pads each content row with `pad(total, vis)` spaces.

use alloc::borrow::Cow;
use alloc::string::String;

/// The cells that a text takes on a terminal: none for a mark that is drawn over the
/// letter before it, two for a wide letter. Every width here is one of these.
pub use vt::str_width as width;

pub const TL: char = '┌';
pub const TR: char = '┐';
pub const BL: char = '└';
pub const BR: char = '┘';
pub const H: char = '─';
pub const V: char = '│';

/// `n` horizontal bars.
pub fn rule(n: usize) -> String {
    core::iter::repeat_n(H, n).collect()
}

/// The box width that fits a widest content row of `content_vis` visible cols,
/// a top `title` + `right` label, and a bottom `label` -- each with >= 1 fill.
pub fn fit(content_vis: usize, title: &str, right: &str, label: &str) -> usize {
    let (t, r, l) = (width(title), width(right), width(label));
    let top_min = if r == 0 { t + 7 } else { t + r + 9 };
    let bottom_min = if l == 0 { 4 } else { l + 6 };
    (content_vis + 4).max(top_min).max(bottom_min)
}

/// A top border of total visible width `total`: `┌─ {title} ─..─ {right} ─┐`.
/// `right` empty -> `┌─ {title} ─..─┐`; both empty -> a plain `┌─..─┐` rule, as
/// `bottom` gives for an empty label. Fill is >= 1 (the caller sizes via `fit`).
pub fn top(total: usize, title: &str, right: &str) -> String {
    let t = width(title);
    let mut s = String::new();
    s.push(TL);
    if title.is_empty() && right.is_empty() {
        s.extend(core::iter::repeat_n(H, total.saturating_sub(2)));
        s.push(TR);
        return s;
    }
    s.push(H);
    s.push(' ');
    s.push_str(title);
    s.push(' ');
    if right.is_empty() {
        let fill = total.saturating_sub(t + 6).max(1);
        s.extend(core::iter::repeat_n(H, fill));
    } else {
        let r = width(right);
        let fill = total.saturating_sub(t + r + 8).max(1);
        s.extend(core::iter::repeat_n(H, fill));
        s.push(' ');
        s.push_str(right);
        s.push(' ');
    }
    s.push(H);
    s.push(TR);
    s
}

/// A bottom border of total visible width `total`: `└─ {label} ─..─┘`. An empty
/// label gives a plain `└─..─┘` rule.
pub fn bottom(total: usize, label: &str) -> String {
    let mut s = String::new();
    s.push(BL);
    if label.is_empty() {
        s.extend(core::iter::repeat_n(H, total.saturating_sub(2)));
    } else {
        let l = width(label);
        s.push(H);
        s.push(' ');
        s.push_str(label);
        s.push(' ');
        let fill = total.saturating_sub(l + 5).max(1);
        s.extend(core::iter::repeat_n(H, fill));
    }
    s.push(BR);
    s
}

/// Trailing spaces to pad a content line `│ {content}{pad} │` whose PLAIN
/// content is `vis` visible cols, to total width `total`.
#[inline]
pub fn pad(total: usize, vis: usize) -> usize {
    total.saturating_sub(vis + 4)
}

/// The blanks before and behind `text` in a column of `w` cells, by the letter that a
/// table's `cols` has for it: `r`, `c`, or `l` for any other.
pub fn pads(text: &str, w: usize, align: u8) -> (usize, usize) {
    let pad = w.saturating_sub(width(text));
    match align {
        b'r' => (pad, 0),
        b'c' => (pad / 2, pad - pad / 2),
        _ => (0, pad),
    }
}

/// `text` in a column of `w` cells. (`{:<w$}` counts characters, not cells.)
pub fn cell(text: &str, w: usize, align: u8) -> String {
    let (before, after) = pads(text, w, align);
    let blanks = |n| core::iter::repeat_n(' ', n);
    blanks(before).chain(text.chars()).chain(blanks(after)).collect()
}

/// A name as it is `drawn` for a person: a control character breaks the row or drives
/// the terminal, so it shows as `?`. Where nobody draws it, it stays as it is.
pub fn shown(name: &str, drawn: bool) -> Cow<'_, str> {
    if !drawn || !name.contains(char::is_control) {
        return Cow::Borrowed(name);
    }
    Cow::Owned(name.chars().map(|c| if c.is_control() { '?' } else { c }).collect())
}

#[cfg(test)]
mod tests {
    use super::*;

    /// Where a terminal that has written `s` stands.
    fn vis(s: &str) -> usize {
        let mut v = vt::Vt::new(200, 2);
        v.feed(s.as_bytes());
        v.cx
    }

    /// Eight letters each, in 8, 8, 8 and 16 cells.
    const NAMES: [&str; 4] = ["plainone", "e\u{301}te\u{301}s.txt", "\u{e9}t\u{e9}s.txt", "\u{65e5}\u{672c}\u{8a9e}\u{306e}\u{540d}\u{524d}\u{3067}\u{3059}"];

    #[test]
    fn a_border_closes_where_the_rows_do() {
        for title in NAMES {
            for (right, label) in [("", ""), ("5 items", ""), (NAMES[3], NAMES[1]), ("", NAMES[3])] {
                for content in [0, 60] {
                    let total = fit(content, title, right, label);
                    assert_eq!(vis(&top(total, title, right)), total, "{title} {right}");
                    assert_eq!(vis(&bottom(total, label)), total, "{label}");
                }
            }
        }
    }

    #[test]
    fn a_column_is_as_wide_for_every_name() {
        for name in NAMES {
            for (align, left) in [(b'l', 0), (b'r', 20 - vis(name)), (b'c', (20 - vis(name)) / 2)] {
                let c = cell(name, 20, align);
                assert_eq!(vis(&c), 20, "{name}");
                assert_eq!(c.find(name), Some(left), "{name}");
            }
            assert_eq!(cell(name, 3, b'l'), name, "a column that is too narrow cuts nothing");
        }
    }

    #[test]
    fn a_name_that_is_drawn_cannot_drive_the_terminal() {
        let bad = "a\u{1b}[2J\nb\u{9b}1m\u{7f}\te\u{301}";
        assert_eq!(shown(bad, true), "a?[2J?b?1m??e\u{301}");
        assert_eq!(shown(bad, false), bad);
        for name in NAMES {
            assert!(matches!(shown(name, true), Cow::Borrowed(n) if n == name));
        }
    }

    #[test]
    fn rule_is_n_bars() {
        assert_eq!(rule(0), "");
        assert_eq!(vis(&rule(5)), 5);
        assert!(rule(3).chars().all(|c| c == H));
    }

    #[test]
    fn top_with_right_is_exact_width() {
        let total = fit(20, "/home/cora", "5 items", "graft = x");
        let line = top(total, "/home/cora", "5 items");
        assert_eq!(vis(&line), total);
        assert!(line.starts_with('┌'));
        assert!(line.ends_with('┐'));
        assert!(line.contains("/home/cora"));
        assert!(line.contains("5 items"));
    }

    #[test]
    fn top_without_right_is_exact_width() {
        let line = top(30, "title", "");
        assert_eq!(vis(&line), 30);
        assert!(line.ends_with('┐'));
    }

    #[test]
    fn top_with_nothing_to_name_is_a_plain_rule() {
        // The frame of an untitled box: a bare rule of the same width as its
        // bottom, never the `┌─  ─` gap a titled border leaves for its title.
        let line = top(12, "", "");
        assert_eq!(vis(&line), 12);
        assert_eq!(line, "┌──────────┐");
        assert_eq!(vis(&top(12, "", "")), vis(&bottom(12, "")));
        // A title alone still reserves its gap.
        assert!(top(12, "t", "").starts_with("┌─ t "));
    }

    #[test]
    fn bottom_with_label_is_exact_width() {
        let line = bottom(40, "graft = a live kernel namespace");
        assert_eq!(vis(&line), 40);
        assert!(line.starts_with('└'));
        assert!(line.ends_with('┘'));
    }

    #[test]
    fn bottom_empty_label_is_a_plain_rule() {
        let line = bottom(12, "");
        assert_eq!(vis(&line), 12);
        assert_eq!(line, "└──────────┘");
    }

    #[test]
    fn fit_makes_pad_nonnegative_and_content_fits() {
        // Box sized to a 50-col content row; the row pads to exactly total-4.
        let total = fit(50, "/d", "9 items", "leg");
        assert!(total >= 54);
        assert_eq!(pad(total, 50), total - 54);
        // A row exactly as wide as the inner area pads to zero.
        assert_eq!(pad(total, total - 4), 0);
    }

    #[test]
    fn content_line_aligns_with_the_borders() {
        // The full assembled line (│ + space + content + pad + space + │) is the
        // same visible width as the top border.
        let content = "drwxr-xr-x  system  -  graft  -  proc/";
        let total = fit(vis(content), "/", "1 items", "graft = x");
        let mut line = String::from("│ ");
        line.push_str(content);
        line.extend(core::iter::repeat_n(' ', pad(total, vis(content))));
        line.push_str(" │");
        assert_eq!(vis(&line), total);
        assert_eq!(vis(&top(total, "/", "1 items")), total);
    }
}

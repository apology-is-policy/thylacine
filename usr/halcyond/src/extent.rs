// halcyond::extent -- where a transcript's characters are on the screen: from
// a row and column to pixels and back, over laid blocks (`layout`). Everything
// reads the pen positions the layout recorded, so kerning, wrapping and
// proportional type need no second calculation.
//
// A row is addressed as `inspect` addresses it: the item in its block and the
// line within it (0 but for a table's rows and a `pre`'s lines). Columns count
// the row's characters; a table's are its source columns, with gaps between
// cells that no glyph covers.
//
// A row is shown on one or more LINES: the laid ones, and a picture is one
// too. A line is named by its number among those that a layout kept, which are
// all lines of the rows it was asked for (`layout::View`).

use alloc::vec::Vec;

use cartoon::{Canvas, Op};

use crate::layout::{paint_glyphs, LaidBlock, LaidLine, Piece, Seg, Sheet};
use crate::raster::GlyphSource;

/// A line of a layout.
#[derive(Clone, Copy)]
enum On<'a> {
    Text(&'a LaidLine),
    Picture(&'a Piece, (i32, i32)),
}

impl On<'_> {
    /// The row it shows part of.
    fn row(&self) -> (usize, usize) {
        let (item, row) = match self {
            On::Text(l) => (l.src_item, l.src_row),
            On::Picture(p, _) => (p.item, p.row),
        };
        (item, if row == usize::MAX { 0 } else { row })
    }

    /// The columns it has, from the first to past the last.
    fn columns(&self) -> (usize, usize) {
        match self {
            On::Text(l) => (l.cols().start, l.cols().end),
            On::Picture(..) => (0, 0),
        }
    }

    /// Its top and its height.
    fn span(&self) -> (i32, i32) {
        match self {
            On::Text(l) => (l.y, l.h),
            On::Picture(p, _) => (p.y, p.h),
        }
    }

    /// Whether its row does not go on below it.
    fn last(&self) -> bool {
        match self {
            On::Text(l) => l.last,
            On::Picture(..) => true,
        }
    }
}

/// How many lines a layout kept.
pub fn lines(laid: &LaidBlock) -> usize {
    laid.lines.len() + laid.pictures.len()
}

/// Line `i`. The pictures stand among the laid lines by their place.
fn on(laid: &LaidBlock, i: usize) -> On<'_> {
    let mut before = 0;
    for p in laid.pictures.iter() {
        // One above it can be without a height.
        let at = laid.lines.partition_point(|l| l.y <= p.y) + before;
        if at > i {
            break;
        }
        if at == i {
            return On::Picture(p, p.picture.unwrap_or_default());
        }
        before += 1;
    }
    On::Text(&laid.lines[i - before])
}

/// The row that line `i` shows part of; an item of `usize::MAX` is none.
pub fn row_on(laid: &LaidBlock, i: usize) -> (usize, usize) {
    on(laid, i).row()
}

/// The first column of line `i`.
pub fn first_col(laid: &LaidBlock, i: usize) -> usize {
    on(laid, i).columns().0
}

/// The line that shows column `col` of a row: the last one that starts at or
/// before it, so a place where the text wrapped is the next line's start. None
/// when the row laid nothing.
pub fn line_of(laid: &LaidBlock, item: usize, sub: usize, col: usize) -> Option<usize> {
    let mut at = None;
    for i in 0..lines(laid) {
        let l = on(laid, i);
        if l.row() == (item, sub) && (at.is_none() || l.columns().0 <= col) {
            at = Some(i);
        }
    }
    at
}

/// The width of a place with no glyph after `l`'s text: a letter of its type.
/// A proportional space is hardly wider than the insert mode's bar.
fn blank_w(l: &LaidLine, sheet: &Sheet, gs: &mut GlyphSource) -> i32 {
    let (face, px) = match l.segs.last() {
        Some(s) => (s.face, s.px),
        None => (sheet.face_body, sheet.body_px),
    };
    let q = gs.advance_fx(face, px, 'n').unwrap_or(0);
    (q / GlyphSource::PEN_SCALE).max(sheet.mark_w).max(1)
}

/// The glyphs of run `s` with the first column that each stands for and its pen.
fn pens<'a>(l: &'a LaidLine, s: &Seg) -> impl Iterator<Item = (usize, i32, &'a crate::layout::LaidGlyph)> {
    let (mut col, mut x) = (s.src_col as usize, s.x);
    l.glyphs_of(s).iter().map(move |g| {
        let at = (col, x, g);
        (col, x) = (col + 1 + g.after as usize, x + g.advance);
        at
    })
}

/// The pixels column `col` takes on `l`. Between two table cells the gap is
/// shared out among the columns it stands for; past the text it is a blank.
pub(crate) fn text_x(l: &LaidLine, col: usize, blank: i32) -> (i32, i32) {
    let mut before: Option<(usize, i32)> = None;
    for s in l.segs.iter() {
        if col < s.src_col as usize {
            if let Some((c, x)) = before {
                let (n, wide) = ((s.src_col as usize - c) as i64, (s.x - x).max(0) as i64);
                let at = |k: usize| x + (wide * k as i64 / n) as i32;
                return (at(col - c), at(col - c + 1));
            }
            return (s.x, s.x);
        }
        let end = l.cols_of(s).end;
        if col < end {
            // What a glyph stands for beside its own column has no width.
            let (at, x, g) = pens(l, s).take_while(|p| p.0 <= col).last().unwrap();
            return if at == col { (x, x + g.advance) } else { (x + g.advance, x + g.advance) };
        }
        before = Some((end, s.x_end));
    }
    let x = before.map_or(l.x0, |b| b.1);
    // What is cut lies right of the tile, all in one place, and behind the last
    // letters kept, which can reach past the edge.
    let x = if l.cut.from < l.cut.to { x.max(l.cut.x) } else { x };
    if col < l.cols().end {
        return (x, x);
    }
    (x, x + blank)
}

/// The pixels column `col` takes on line `i`. A picture is one place, whatever
/// the column.
pub fn col_x(laid: &LaidBlock, i: usize, col: usize, sheet: &Sheet, gs: &mut GlyphSource) -> (i32, i32) {
    match on(laid, i) {
        On::Text(l) => text_x(l, col, blank_w(l, sheet, gs)),
        On::Picture(_, (x, w)) => (x, x + w),
    }
}

/// The column of line `i` under block-relative `x`: the character that covers
/// it, the first one left of the text, and past the text the row's end -- or
/// the line's last character where the row goes on below.
pub fn col_at(laid: &LaidBlock, i: usize, x: i32) -> usize {
    let On::Text(l) = on(laid, i) else {
        return 0;
    };
    let (mut lo, hi) = on(laid, i).columns();
    // Their right edges stand in order.
    let mut to = hi;
    while lo < to {
        let mid = lo + (to - lo) / 2;
        if x < text_x(l, mid, 0).1 {
            to = mid;
        } else {
            lo = mid + 1;
        }
    }
    if lo < hi {
        return lo;
    }
    if l.last {
        hi
    } else {
        hi.saturating_sub(1)
    }
}

/// Line `i`'s box. The empty line between two paragraphs is laid with no
/// height of its own; what stands on it takes the gap to the line below.
pub fn line_box(laid: &LaidBlock, i: usize, sheet: &Sheet) -> (i32, i32) {
    let (y, h) = on(laid, i).span();
    if h > 0 {
        return (y, h);
    }
    let pitch = ((sheet.body_px * sheet.lh_body) as i32).max(1);
    // Lines are laid downward, and any number may share this one's y.
    let below = laid.lines.get(laid.lines.partition_point(|l| l.y <= y)).map(|l| l.y);
    let picture = laid.pictures.iter().map(|p| p.y).find(|&p| p >= y);
    let gap = below.into_iter().chain(picture).min().map(|n| n - y);
    (y, gap.unwrap_or(pitch).min(pitch))
}

/// What a selection or a caret covers on one line.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct Span {
    pub line: usize,
    /// The columns, from `a` up to `b`.
    pub a: usize,
    pub b: usize,
    /// Block-relative pixels.
    pub x: i32,
    pub y: i32,
    pub w: i32,
    pub h: i32,
}

/// What columns `a..b` of the row on line `i` cover there, if anything. What
/// lies past the last glyph -- the row's end, the part of a `pre` line cut at
/// its box -- is one blank on the row's last line. A picture is one piece,
/// whatever the columns.
pub fn span_on(
    laid: &LaidBlock,
    i: usize,
    a: usize,
    b: usize,
    sheet: &Sheet,
    gs: &mut GlyphSource,
) -> Option<Span> {
    let l = on(laid, i);
    let (lo, hi) = l.columns();
    let (from, to) = if l.last() {
        (a.max(lo).min(hi), b.min(hi + 1))
    } else {
        (a.max(lo), b.min(hi))
    };
    if a >= b || from >= to {
        return None;
    }
    let (x0, x1) = (col_x(laid, i, from, sheet, gs).0, col_x(laid, i, to - 1, sheet, gs).1);
    let (y, h) = line_box(laid, i, sheet);
    Some(Span { line: i, a: from, b: to, x: x0, y, w: (x1 - x0).max(1), h })
}

/// The box around columns `a..b` of a row, over every line it wrapped onto:
/// x, y, width and height, block-relative.
pub fn bounds(
    laid: &LaidBlock,
    row: (usize, usize),
    (a, b): (usize, usize),
    sheet: &Sheet,
    gs: &mut GlyphSource,
) -> Option<(i32, i32, i32, i32)> {
    let mut all: Option<(i32, i32, i32, i32)> = None;
    for i in (0..lines(laid)).filter(|&i| row_on(laid, i) == row) {
        if let Some(s) = span_on(laid, i, a, b, sheet, gs) {
            let (x0, y0, x1, y1) = all.unwrap_or((s.x, s.y, s.x + s.w, s.y + s.h));
            all = Some((x0.min(s.x), y0.min(s.y), x1.max(s.x + s.w), y1.max(s.y + s.h)));
        }
    }
    all.map(|(x0, y0, x1, y1)| (x0, y0, x1 - x0, y1 - y0))
}

/// Fill `s` in `bg` and draw its characters again in `ink`. A picture is
/// framed, not covered.
#[allow(clippy::too_many_arguments)]
pub fn paint_span(
    to: &mut Canvas<'_>,
    laid: &LaidBlock,
    y0: i32,
    s: &Span,
    bg: u32,
    ink: u32,
    sheet: &Sheet,
    gs: &mut GlyphSource,
) {
    let On::Text(l) = on(laid, s.line) else {
        return outline(to, y0, s, bg, sheet);
    };
    to.cart.ops.push(Op::Rect { x: s.x, y: y0 + s.y, w: s.w as u32, h: s.h as u32, color: bg });
    let mut refs = Vec::new();
    for seg in l.segs.iter() {
        let of = |col: usize| pens(l, seg).take_while(|p| p.0 < col).count();
        let (from, end) = (of(s.a), of(s.b));
        if from >= end {
            continue;
        }
        let x = pens(l, seg).nth(from).map_or(seg.x, |p| p.1);
        paint_glyphs(to, gs, (seg.face, seg.px), &l.glyphs_of(seg)[from..end], (x, y0 + l.baseline), ink, &mut refs);
    }
}

/// A frame inside `s`'s edges.
pub fn outline(to: &mut Canvas<'_>, y0: i32, s: &Span, color: u32, sheet: &Sheet) {
    let t = sheet.hairline.max(1).min(s.w).min(s.h);
    let y = y0 + s.y;
    for (x, y, w, h) in [
        (s.x, y, s.w, t),
        (s.x, y + s.h - t, s.w, t),
        (s.x, y, t, s.h),
        (s.x + s.w - t, y, t, s.h),
    ] {
        to.cart.ops.push(Op::Rect { x, y, w: w as u32, h: h as u32, color });
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use cartoon::Cartoon;
    use crate::layout::{daylight_sheet, lay, layout_block, render_block, sheet_for, Edge, Lead, View};
    use crate::transcript::{Block, Item, Transcript};
    use alloc::format;

    use beacon::wire::{self, Op as BOp};
    use libhalcyon::instrument::{Bundle, Profile};

    /// The pieces of columns `a..b` of a row, one per laid line it wrapped onto.
    fn spans(
        laid: &LaidBlock,
        item: usize,
        sub: usize,
        a: usize,
        b: usize,
        sheet: &Sheet,
        gs: &mut GlyphSource,
    ) -> Vec<Span> {
        let its = (0..lines(laid)).filter(|&i| row_on(laid, i) == (item, sub));
        let all: Vec<Span> = its.filter_map(|i| span_on(laid, i, a, b, sheet, gs)).collect();
        let boxed = all.iter().fold(None, |acc: Option<(i32, i32, i32, i32)>, s| {
            let (x0, y0, x1, y1) = acc.unwrap_or((i32::MAX, i32::MAX, i32::MIN, i32::MIN));
            Some((x0.min(s.x), y0.min(s.y), x1.max(s.x + s.w), y1.max(s.y + s.h)))
        });
        assert_eq!(
            bounds(laid, (item, sub), (a, b), sheet, gs),
            boxed.map(|(x0, y0, x1, y1)| (x0, y0, x1 - x0, y1 - y0)),
        );
        all
    }

    fn sheets() -> [Sheet; 2] {
        [daylight_sheet(100), sheet_for(&Bundle::builtin(Profile::Instrument), 100, 1280)]
    }

    /// A document zone with prose that wraps, an empty line, a table with a
    /// right-aligned column, a `pre` with a line past any box, and an object
    /// in the middle of a line; and a plain zone, which is set in mono.
    fn blocks() -> Transcript {
        let mut t = Transcript::new(libhalcyon::theme::daylight_palette());
        let mut b = Vec::new();
        wire::open(&mut b, BOp::Zone, &[("k", "output")]);
        b.extend_from_slice("Prose of some length, with VAWA kerning pairs, that wraps here and there.\n\n".as_bytes());
        b.extend_from_slice(b"see ");
        wire::open(&mut b, BOp::Obj, &[("type", "path"), ("ref", "/lib/ndb")]);
        b.extend_from_slice(b"/lib/ndb");
        wire::close(&mut b, BOp::Obj);
        b.extend_from_slice(b" for more\n");
        wire::open(&mut b, BOp::Table, &[("cols", "lr"), ("hdr", "1")]);
        for (x, y) in [("NAME", "SIZE"), ("version", "4"), ("x", "1048576")] {
            wire::open(&mut b, BOp::Row, &[]);
            for c in [x, y] {
                wire::open(&mut b, BOp::Cell, &[]);
                b.extend_from_slice(c.as_bytes());
                wire::close(&mut b, BOp::Cell);
            }
            wire::close(&mut b, BOp::Row);
            b.extend_from_slice(b"\n");
        }
        wire::close(&mut b, BOp::Table);
        wire::open(&mut b, BOp::Pre, &[]);
        b.extend_from_slice(b"fn main() {\n");
        b.extend_from_slice(format!("    {}\n\n}}\n", "wide ".repeat(60)).as_bytes());
        wire::close(&mut b, BOp::Pre);
        wire::close(&mut b, BOp::Zone);
        wire::open(&mut b, BOp::Zone, &[("k", "output")]);
        b.extend_from_slice(b"raw terminal output long enough to be broken at the character, not the word\nok\n");
        wire::close(&mut b, BOp::Zone);
        t.feed(&b);
        t
    }

    fn each(mut f: impl FnMut(&Block, &LaidBlock, &Sheet, &mut GlyphSource, &str)) {
        let t = blocks();
        let mut gs = GlyphSource::new_vendored(512);
        for (n, sheet) in sheets().iter().enumerate() {
            for w in [220, 420, 900] {
                for b in t.frozen_blocks().iter() {
                    let laid = layout_block(b, w, sheet, &mut gs);
                    f(b, &laid, sheet, &mut gs, &format!("sheet {n} width {w} block {}", b.id));
                }
            }
        }
    }

    #[test]
    fn a_column_and_its_pixels_find_each_other() {
        let (mut wrapped, mut gaps, mut cut) = (0, 0, 0);
        each(|b, laid, sheet, gs, at| {
            for (i, l) in laid.lines.iter().enumerate() {
                if l.src_item == usize::MAX {
                    continue;
                }
                let (item, sub) = row_on(laid, i);
                let (lo, hi) = on(laid, i).columns();
                let blank = blank_w(l, sheet, gs);
                for c in lo..hi {
                    assert_eq!(line_of(laid, item, sub, c), Some(i), "{at} line {i} col {c}");
                    let (x0, x1) = text_x(l, c, blank);
                    assert!(x1 >= x0, "{at} line {i} col {c}: {x0}..{x1}");
                    if x1 > x0 {
                        assert_eq!(col_at(laid, i, x0), c, "{at} line {i}: left edge");
                        assert_eq!(col_at(laid, i, x1 - 1), c, "{at} line {i}: right edge");
                    }
                    let covered = l.segs.iter().any(|s| l.cols_of(s).contains(&c));
                    gaps += usize::from(!covered);
                }
                assert_eq!(col_at(laid, i, -50), lo, "{at} line {i}: left of the text");
                if l.last {
                    assert_eq!(col_at(laid, i, 100_000), hi, "{at} line {i}: past the row's end");
                    assert_eq!(line_of(laid, item, sub, hi), Some(i));
                    assert_eq!(line_of(laid, item, sub, 5000), Some(i), "{at}: past what was laid");
                    let (x0, x1) = text_x(l, hi, blank);
                    assert_eq!(x0, l.segs.last().map_or(l.x0, |s| s.x_end));
                    assert_eq!(x1, x0 + blank);
                    if let Item::Pre(lines) = &b.items[item] {
                        assert_eq!(hi, lines[sub].cells.len(), "{at} line {i}: also what is cut");
                    }
                    cut += usize::from(l.cut.from < l.cut.to);
                } else {
                    wrapped += 1;
                    assert_eq!(col_at(laid, i, 100_000), hi - 1, "{at} line {i}: the row goes on below");
                }
            }
        });
        assert!(wrapped > 8 && gaps > 8 && cut > 0, "{wrapped} wrapped, {gaps} gaps, {cut} cut");
    }

    #[test]
    fn the_pieces_of_a_row_meet_wherever_it_is_parted() {
        each(|b, laid, sheet, gs, at| {
            for (item, it) in b.items.iter().enumerate() {
                for sub in 0..it.flat_rows() {
                    let its = |i: &usize| row_on(laid, *i) == (item, sub);
                    let end = on(laid, (0..lines(laid)).rfind(its).unwrap()).columns().1;
                    let whole = spans(laid, item, sub, 0, end + 1, sheet, gs);
                    assert_eq!(
                        whole.len(),
                        (0..lines(laid)).filter(its).count(),
                        "{at} item {item}.{sub}: a piece for every line"
                    );
                    let sum = |v: &[Span]| v.iter().map(|s| s.w).sum::<i32>();
                    for m in 1..=end {
                        let left = spans(laid, item, sub, 0, m, sheet, gs);
                        let right = spans(laid, item, sub, m, end + 1, sheet, gs);
                        let (l, r) = (left.last().unwrap(), right[0]);
                        // The padding of a pill or a code island belongs to
                        // no character: only a whole piece runs across it.
                        let pad = if l.line == r.line { r.x - (l.x + l.w) } else { 0 };
                        let run_starts = laid.lines[r.line].segs.iter().any(|s| s.src_col as usize == m);
                        assert!(pad == 0 || (pad > 0 && run_starts), "{at} item {item}.{sub} at {m}: {pad}");
                        assert_eq!(sum(&left) + pad + sum(&right), sum(&whole), "{at} item {item}.{sub} at {m}");
                        assert!(l.line < r.line || l.b == r.a);
                    }
                    assert!(spans(laid, item, sub, 3, 3, sheet, gs).is_empty(), "no columns, no piece");
                }
            }
        });
    }

    #[test]
    fn what_stands_past_the_laid_text_is_one_blank_at_its_end() {
        each(|b, laid, sheet, gs, at| {
            for (item, it) in b.items.iter().enumerate() {
                let Item::Pre(lines) = it else { continue };
                let (sub, i) = (1, line_of(laid, item, 1, 0).unwrap());
                let (l, hi) = (&laid.lines[i], on(laid, i).columns().1);
                if hi == lines[sub].cells.len() {
                    continue;
                }
                let s = spans(laid, item, sub, hi + 9, hi + 10, sheet, gs);
                assert_eq!(s.len(), 1, "{at}");
                assert_eq!((s[0].x, s[0].w), (l.segs.last().unwrap().x_end, blank_w(l, sheet, gs)));
            }
        });
    }

    #[test]
    fn a_mark_shows_on_each_of_several_empty_lines() {
        let mut t = Transcript::new(libhalcyon::theme::daylight_palette());
        let mut b = Vec::new();
        wire::open(&mut b, BOp::Zone, &[("k", "output")]);
        wire::open(&mut b, BOp::Obj, &[("type", "path"), ("ref", "/lib/ndb")]);
        b.extend_from_slice(b"prose");
        wire::close(&mut b, BOp::Obj);
        b.extend_from_slice(b"\n\n\n\nmore\n");
        wire::close(&mut b, BOp::Zone);
        t.feed(&b);
        let mut gs = GlyphSource::new_vendored(512);
        let sheet = &sheets()[1];
        let laid = layout_block(&t.frozen_blocks()[0], 400, sheet, &mut gs);
        let flat: Vec<usize> = (0..laid.lines.len()).filter(|&i| laid.lines[i].h == 0).collect();
        assert_eq!(flat, [1, 2, 3], "premise: paragraph breaks have no height");
        let more = laid.lines[4].y;
        for i in flat {
            let (y, h) = line_box(&laid, i, sheet);
            assert!(h > 2 && y + h <= more, "line {i}: {y} {h}, the next text at {more}");
        }
    }

    #[test]
    fn a_mark_on_an_empty_line_stays_above_the_next_one() {
        let mut flat = 0;
        each(|b, laid, sheet, gs, at| {
            for (item, it) in b.items.iter().enumerate() {
                if !matches!(it, Item::Line(l) if l.cells.is_empty()) {
                    continue;
                }
                let i = line_of(laid, item, 0, 0).unwrap();
                let s = spans(laid, item, 0, 0, 1, sheet, gs);
                assert_eq!(s.len(), 1);
                assert!(s[0].h > 2, "{at}: {:?}", s[0]);
                assert!(s[0].y + s[0].h <= laid.lines[i + 1].y, "{at}: {:?}", s[0]);
                let prose = laid.lines.iter().find(|l| l.src_item == 0).unwrap();
                assert_eq!(s[0].x, prose.segs[0].x, "{at}: at the text's own inset");
                flat += usize::from(laid.lines[i].h == 0);
            }
        });
        assert!(flat > 0, "the Instrument sheet's paragraph break has no height");
    }

    /// A painted span's characters land on the ones under it.
    #[test]
    fn a_filled_span_draws_the_same_glyphs_in_the_other_ink() {
        const INK: u32 = 0xff12_3456;
        each(|_, laid, sheet, gs, at| {
            let mut plain = Cartoon::new();
            render_block(&mut plain, laid, 40, gs);
            let mut glyphs = Vec::new();
            for op in plain.ops.iter() {
                if let Op::Glyphs { baseline_x, baseline_y, start, count, .. } = *op {
                    let mut x = baseline_x;
                    for g in &plain.runs[start as usize..(start + count) as usize] {
                        glyphs.push((g.glyph, x, baseline_y));
                        x += g.advance;
                    }
                }
            }
            for (i, l) in laid.lines.iter().enumerate() {
                let (lo, hi) = on(laid, i).columns();
                for (a, b) in [(lo, hi), (lo + 1, hi.saturating_sub(2)), (hi / 2, hi / 2 + 1)] {
                    if l.src_item == usize::MAX || a < lo || a >= b || b > hi {
                        continue;
                    }
                    let (item, sub) = row_on(laid, i);
                    let s = spans(laid, item, sub, a, b, sheet, gs);
                    let s = s.iter().find(|s| s.line == i).unwrap();
                    let mut cart = Cartoon::new();
                    paint_span(&mut Canvas::list(&mut cart), laid, 40, s, 7, INK, sheet, gs);
                    assert!(matches!(cart.ops[0], Op::Rect { color: 7, .. }), "the ground first");
                    let mut n = 0;
                    for op in cart.ops[1..].iter() {
                        let Op::Glyphs { baseline_x, baseline_y, color, start, count, .. } = *op else {
                            panic!("{at}: something else painted");
                        };
                        assert_eq!(color, INK);
                        let mut x = baseline_x;
                        for g in &cart.runs[start as usize..(start + count) as usize] {
                            assert!(glyphs.contains(&(g.glyph, x, baseline_y)), "{at} line {i}");
                            x += g.advance;
                            n += 1;
                        }
                    }
                    let covered: usize = l
                        .segs
                        .iter()
                        .map(|s| b.min(l.cols_of(s).end).saturating_sub(a.max(l.cols_of(s).start)))
                        .sum();
                    assert_eq!(n, covered, "{at} line {i} {a}..{b}");
                }
            }
        });
    }

    #[test]
    fn an_image_is_one_place_and_is_framed_not_covered() {
        let mut t = Transcript::new(libhalcyon::theme::daylight_palette());
        assert!(t.inject_image(60, 40, alloc::vec![0xff00_ff00; 60 * 40]));
        let mut gs = GlyphSource::new_vendored(64);
        for sheet in sheets().iter() {
            let laid = layout_block(&t.frozen_blocks()[0], 400, sheet, &mut gs);
            let img = &laid.images[0];
            let s = spans(&laid, 0, 0, 0, 1, sheet, &mut gs);
            assert_eq!(s.len(), 1);
            assert_eq!((s[0].x, s[0].y, s[0].w, s[0].h), (img.x, img.y, 60, 40));
            // A line of text shown as an image is one place at every column.
            assert_eq!(spans(&laid, 0, 0, 5, 6, sheet, &mut gs), s);
            let mut cart = Cartoon::new();
            paint_span(&mut Canvas::list(&mut cart), &laid, 10, &s[0], 7, 8, sheet, &mut gs);
            assert_eq!(cart.ops.len(), 4);
            for op in cart.ops.iter() {
                let Op::Rect { x, y, w, h, color } = *op else { panic!() };
                assert_eq!(color, 7);
                assert!(w == 60 || h == 40, "along an edge");
                assert!(w.min(h) <= 2, "a line, not a fill");
                assert!(x >= img.x && x + w as i32 <= img.x + 60 && y >= img.y + 10 && y + h as i32 <= img.y + 50);
            }
        }
    }

    /// A frame keeps the lines it shows. What it says of one is what the whole
    /// block's layout does.
    #[test]
    fn a_line_of_a_cut_view_covers_what_it_does_in_the_whole() {
        let (mut parted, mut kept) = (0, 0);
        each(|b, laid, sheet, gs, at| {
            let w = at.split(' ').nth(3).unwrap().parse().unwrap();
            for top in (0..laid.height).step_by(23) {
                let view = View::Rows(top, top + 40);
                let (cut, _) = lay(b, w, sheet, gs, None, &Edge::default(), &Lead::default(), None, view, None);
                for i in 0..lines(&cut) {
                    let (y, h) = on(&cut, i).span();
                    let row = row_on(&cut, i);
                    if row.0 == usize::MAX || y + h <= top || y >= top + 40 {
                        continue;
                    }
                    let (lo, hi) = on(&cut, i).columns();
                    let whole = line_of(laid, row.0, row.1, lo).unwrap();
                    assert_eq!(on(laid, whole).span(), (y, h), "{at}: line {i} from {top}");
                    for (a, b) in [(lo, hi + 1), (hi, hi + 1), (lo + 1, hi)] {
                        let there = span_on(laid, whole, a, b, sheet, gs).map(|s| Span { line: i, ..s });
                        assert_eq!(span_on(&cut, i, a, b, sheet, gs), there, "{at}: line {i} from {top}, {a}..{b}");
                    }
                    assert_eq!(col_at(&cut, i, 100_000), col_at(laid, whole, 100_000), "{at}: line {i} from {top}");
                    kept += 1;
                    parted += usize::from(!on(&cut, i).last());
                }
            }
        });
        assert!(kept > 100 && parted > 20, "premise: {kept} lines, {parted} of rows that go on");
    }

    #[test]
    fn a_row_that_laid_nothing_has_no_line() {
        let mut gs = GlyphSource::new_vendored(64);
        let t = blocks();
        let sheet = &sheets()[0];
        let laid = layout_block(&t.frozen_blocks()[0], 400, sheet, &mut gs);
        assert_eq!(line_of(&laid, 99, 0, 0), None);
        assert!(spans(&laid, 99, 0, 0, 5, sheet, &mut gs).is_empty());
    }
}

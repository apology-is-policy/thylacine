// halcyond::inspect -- the text a reader moves through in NOR and VIS
// (docs/HALCYON-INTERACTION-TRANSCRIPT.md).
//
// Entering NOR freezes the view: copies of the two parts that still change,
// the transcript's open block and what follows it (a tile's live grid, the
// console's pending line), behind the frozen blocks that existed then. Output
// goes on into the transcript and is not in the view. So a row's place in the
// list made at entry never changes, and a position is a (row, column) in it.
//
// Only the transcript's budget takes anything away, whole blocks from the
// front: the rows below `gone` have no text any more.

use alloc::string::String;
use alloc::vec::Vec;

use textnav::Lines;
pub use textnav::Pos;

use cartoon::{Cartoon, Op};

use crate::extent;
use crate::input::{Act, Keys};
use crate::layout::{LaidBlock, Sheet};
use crate::menu::Placed;
use crate::modeview::DisplayMode;
use crate::raster::GlyphSource;
use crate::transcript::{Block, Item, TCell, Transcript};

/// Where a row's text is: the block's place in the view, its item, and the
/// line within it (0 but for a table's rows and a `pre`'s lines).
#[derive(Clone, Copy, PartialEq, Eq, PartialOrd, Ord, Debug)]
struct Row {
    block: u32,
    item: u32,
    sub: u32,
}

/// A part of the view.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Part {
    /// An index into the transcript's frozen blocks as they are now.
    Frozen(usize),
    Open,
    Tail,
}

/// What a motion key asks for, but for the ones that follow displayed lines.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Motion {
    Left,
    Right,
    WordForward,
    LongWordForward,
    WordEnd,
    WordBack,
    LineStart,
    LineEnd,
    Top,
    Bottom,
    NextObject,
    PrevObject,
}

pub struct Inspection {
    rows: Vec<Row>,
    /// The transcript's counts of what it had dropped, at entry.
    first_block: u64,
    first_row: u64,
    /// How many of its frozen blocks are in the view, and their rows.
    frozen: usize,
    frozen_rows: usize,
    open: Block,
    tail: Block,
    /// What a tile showed around the text at entry: a cleared screen pinned to
    /// the top, the line that says its program has ended.
    pub pinned: bool,
    pub ended: bool,
    /// The count and the prefix typed so far.
    pub keys: Keys,
    caret: Pos,
    anchor: Option<Pos>,
    /// The x a vertical motion started from, kept while they follow each other.
    goal: Option<i32>,
    /// The budget dropped something the reader held, and nobody has said so.
    expired: bool,
}

/// One row's text.
enum Text<'a> {
    Cells(&'a [TCell]),
    /// A table row as it stood on the terminal: each cell at its source
    /// column, blanks between.
    Table(&'a [Vec<TCell>], &'a [usize]),
    None,
}

impl<'a> Text<'a> {
    fn of(b: &'a Block, item: usize, sub: usize) -> Text<'a> {
        match b.items.get(item) {
            Some(Item::Line(l)) => Text::Cells(&l.cells),
            Some(Item::Pre(lines)) => lines.get(sub).map_or(Text::None, |l| Text::Cells(&l.cells)),
            Some(Item::Table(t)) => match (t.rows.get(sub), t.starts.get(sub)) {
                (Some(cells), Some(starts)) => Text::Table(cells, starts),
                _ => Text::None,
            },
            _ => Text::None,
        }
    }

    fn len(&self) -> usize {
        match self {
            Text::Cells(c) => c.len(),
            Text::Table(cells, starts) => {
                cells.iter().zip(starts.iter()).map(|(c, s)| s + c.len()).max().unwrap_or(0)
            }
            Text::None => 0,
        }
    }

    /// The character at `col` and its style; a blank between cells has none.
    fn at(&self, col: usize) -> Option<(char, Option<u16>)> {
        match self {
            Text::Cells(c) => c.get(col).map(|c| (c.ch, Some(c.style))),
            Text::Table(cells, starts) => {
                let hit = cells
                    .iter()
                    .zip(starts.iter())
                    .find_map(|(c, &s)| c.get(col.checked_sub(s)?));
                match hit {
                    Some(c) => Some((c.ch, Some(c.style))),
                    None => (col < self.len()).then_some((' ', None)),
                }
            }
            Text::None => None,
        }
    }
}

/// The view's text, over the transcript that holds its frozen part.
struct View<'a> {
    i: &'a Inspection,
    t: &'a Transcript,
}

impl View<'_> {
    fn text(&self, row: usize) -> Text<'_> {
        match self.i.place(self.t, row) {
            Some((part, item, sub)) => self.i.block(self.t, part).map_or(Text::None, |b| Text::of(b, item, sub)),
            None => Text::None,
        }
    }

    fn is_image(&self, row: usize) -> bool {
        self.i
            .place(self.t, row)
            .and_then(|(part, item, _)| self.i.block(self.t, part)?.items.get(item))
            .is_some_and(|i| matches!(i, Item::Image { .. }))
    }

    /// The object (its index in the block's table, plus one) at `p`; 0: none.
    fn obj(&self, p: Pos) -> u16 {
        let Some((part, item, sub)) = self.i.place(self.t, p.0) else {
            return 0;
        };
        let Some(b) = self.i.block(self.t, part) else {
            return 0;
        };
        let style = Text::of(b, item, sub).at(p.1).and_then(|c| c.1);
        style.and_then(|s| b.styles.get(s as usize)).map_or(0, |s| s.obj)
    }

    /// The first columns of the object runs on a row.
    fn runs(&self, row: usize) -> Vec<usize> {
        let Some((part, item, sub)) = self.i.place(self.t, row) else {
            return Vec::new();
        };
        match self.i.block(self.t, part) {
            Some(b) if !b.objs.is_empty() => {
                let n = Text::of(b, item, sub).len();
                let mut last = 0;
                let mut out = Vec::new();
                for c in 0..n {
                    let o = self.obj((row, c));
                    if o != 0 && o != last {
                        out.push(c);
                    }
                    last = o;
                }
                out
            }
            _ => Vec::new(),
        }
    }
}

impl Lines for View<'_> {
    fn rows(&self) -> usize {
        self.i.rows.len()
    }
    fn len(&self, row: usize) -> usize {
        self.text(row).len()
    }
    fn at(&self, row: usize, col: usize) -> Option<char> {
        self.text(row).at(col).map(|c| c.0)
    }
}

impl Inspection {
    /// Freeze the view of `t` followed by `tail`, the caret at column `col` of
    /// line `sub` of the tail's item `item` (its last row when there is none
    /// such).
    pub fn new(t: &Transcript, tail: Block, (item, sub, col): (usize, usize, usize)) -> Inspection {
        let frozen = t.frozen_blocks().len();
        let mut i = Inspection {
            rows: Vec::new(),
            first_block: t.blocks_dropped(),
            first_row: t.rows_dropped(),
            frozen,
            frozen_rows: 0,
            open: t.open_block().clone(),
            tail,
            pinned: false,
            ended: false,
            keys: Keys::default(),
            caret: (0, 0),
            anchor: None,
            goal: None,
            expired: false,
        };
        for (n, b) in t.frozen_blocks().iter().enumerate() {
            push_rows(&mut i.rows, n, b);
        }
        i.frozen_rows = i.rows.len();
        push_rows(&mut i.rows, frozen, &i.open);
        push_rows(&mut i.rows, frozen + 1, &i.tail);
        let row = i.row_of(t, Part::Tail, item, sub).unwrap_or(i.rows.len().saturating_sub(1));
        i.stand(t, (row, col));
        i
    }

    /// How many of the transcript's frozen blocks are still in the view: that
    /// many from its front.
    pub fn frozen_left(&self, t: &Transcript) -> usize {
        let gone = t.blocks_dropped().saturating_sub(self.first_block);
        self.frozen.saturating_sub(usize::try_from(gone).unwrap_or(usize::MAX))
    }

    /// The oldest row that still has its text.
    fn gone(&self, t: &Transcript) -> usize {
        let gone = t.rows_dropped().saturating_sub(self.first_row);
        usize::try_from(gone).unwrap_or(usize::MAX).min(self.frozen_rows)
    }

    /// A part's block as the view shows it.
    pub fn block<'a>(&'a self, t: &'a Transcript, part: Part) -> Option<&'a Block> {
        match part {
            Part::Frozen(n) if n < self.frozen_left(t) => t.frozen_blocks().get(n),
            Part::Frozen(_) => None,
            Part::Open => Some(&self.open),
            Part::Tail => Some(&self.tail),
        }
    }

    /// The part, item and line of a row. None for one that is gone.
    pub fn place(&self, t: &Transcript, row: usize) -> Option<(Part, usize, usize)> {
        let r = self.rows.get(row)?;
        let n = r.block as usize;
        let part = if n < self.frozen {
            Part::Frozen(n.checked_sub(self.frozen - self.frozen_left(t))?)
        } else if n == self.frozen {
            Part::Open
        } else {
            Part::Tail
        };
        Some((part, r.item as usize, r.sub as usize))
    }

    /// The row at a place, the inverse of `place`. None for a block that is
    /// not in the view, such as one frozen since entry.
    pub fn row_of(&self, t: &Transcript, part: Part, item: usize, sub: usize) -> Option<usize> {
        let block = match part {
            Part::Frozen(n) if n < self.frozen_left(t) => n + (self.frozen - self.frozen_left(t)),
            Part::Frozen(_) => return None,
            Part::Open => self.frozen,
            Part::Tail => self.frozen + 1,
        };
        let key = Row { block: block as u32, item: item as u32, sub: sub as u32 };
        self.rows.binary_search(&key).ok()
    }

    /// The bytes this view holds beyond the transcript's own.
    pub fn cost(&self) -> usize {
        self.rows.len() * core::mem::size_of::<Row>()
            + self.open.footprint()
            + self.tail.footprint()
    }

    /// The bytes of the copies follow the palette (a theme change).
    pub fn remap_palette(&mut self, old: vt::Palette, new: vt::Palette) {
        self.open.remap_palette(old, new);
        self.tail.remap_palette(old, new);
    }

    pub fn row_count(&self) -> usize {
        self.rows.len()
    }

    /// How many of the rows are the transcript's, not the tail's.
    pub fn history_rows(&self) -> usize {
        self.frozen_rows + self.open.flat_rows()
    }

    pub fn caret(&self) -> Pos {
        self.caret
    }

    /// Both ends of the selection in text order, the last one included.
    pub fn selection(&self) -> Option<(Pos, Pos)> {
        self.anchor.map(|a| (a.min(self.caret), a.max(self.caret)))
    }

    /// `v`: start selecting at the caret, or stop.
    pub fn toggle_select(&mut self) {
        self.anchor = match self.anchor {
            Some(_) => None,
            None => Some(self.caret),
        };
    }

    pub fn deselect(&mut self) {
        self.anchor = None;
    }

    /// Put the caret at `p`, or the nearest place in the view a caret can be.
    fn stand(&mut self, t: &Transcript, p: Pos) {
        let v = View { i: self, t };
        let row = p.0.min(self.rows.len().saturating_sub(1)).max(self.gone(t));
        let col = if row == p.0 { p.1.min(v.len(row)) } else { 0 };
        self.caret = textnav::group_start(&v, (row, col));
    }

    /// Let go of what the budget has dropped since the last look: the caret
    /// moves to the oldest row left, and a selection with an end that went is
    /// no selection.
    pub fn settle(&mut self, t: &Transcript) {
        let gone = self.gone(t);
        if self.caret.0 < gone || self.anchor.is_some_and(|a| a.0 < gone) {
            self.anchor = None;
            self.expired = true;
            if self.caret.0 < gone {
                self.goal = None;
                self.stand(t, (gone, 0));
            }
        }
    }

    /// Whether `settle` let go of anything since this was last asked.
    pub fn take_expired(&mut self) -> bool {
        core::mem::take(&mut self.expired)
    }

    /// Do what a key asked for, as far as it is the view's to do: the rest is
    /// the host's. `half` is half a page in displayed lines; `lay` as
    /// `go_lines` takes it.
    pub fn act(
        &mut self,
        t: &Transcript,
        act: Act,
        half: i32,
        sheet: &Sheet,
        gs: &mut GlyphSource,
        lay: impl FnMut(&Block, &mut GlyphSource) -> LaidBlock,
    ) {
        self.settle(t);
        match act {
            Act::Move(m, n) => self.go(t, m, n),
            Act::Row(n) => self.go_row(t, n),
            Act::Lines(n) => self.go_lines(t, n, sheet, gs, lay),
            Act::HalfPages(n) => self.go_lines(t, n.saturating_mul(half), sheet, gs, lay),
            Act::Select => self.toggle_select(),
            Act::Escape => self.deselect(),
            Act::Nothing | Act::Yank | Act::Paste | Act::Insert | Act::Open | Act::ReadOnly => {}
        }
    }

    /// Move the caret `n` times by `m`.
    pub fn go(&mut self, t: &Transcript, m: Motion, n: usize) {
        for _ in 0..n.max(1) {
            let was = self.caret;
            let to = self.step(t, m);
            self.goal = None;
            self.stand(t, to);
            if self.caret == was {
                break;
            }
        }
    }

    /// The caret at row `n` of what is left, counting from 1, or the last row.
    pub fn go_row(&mut self, t: &Transcript, n: usize) {
        self.goal = None;
        let row = self.gone(t).saturating_add(n.saturating_sub(1)).min(self.rows.len().saturating_sub(1));
        self.stand(t, (row, 0));
    }

    fn step(&self, t: &Transcript, m: Motion) -> Pos {
        let v = View { i: self, t };
        let p = self.caret;
        match m {
            Motion::Left => textnav::prev_pos(&v, p).unwrap_or(p),
            Motion::Right => textnav::next_pos(&v, textnav::group_end(&v, p)).unwrap_or(p),
            Motion::WordForward => textnav::word_forward(&v, p, false),
            Motion::LongWordForward => textnav::word_forward(&v, p, true),
            Motion::WordEnd => textnav::word_end(&v, textnav::group_end(&v, p)),
            Motion::WordBack => textnav::word_back(&v, p),
            Motion::LineStart => (p.0, 0),
            Motion::LineEnd => (p.0, v.len(p.0)),
            Motion::Top => (self.gone(t), p.1.min(v.len(self.gone(t)))),
            Motion::Bottom => {
                let last = self.rows.len().saturating_sub(1);
                (last, p.1.min(v.len(last)))
            }
            Motion::NextObject => (p.0..self.rows.len())
                .find_map(|r| v.runs(r).into_iter().map(|c| (r, c)).find(|&q| q > p))
                .unwrap_or(p),
            Motion::PrevObject => (self.gone(t)..=p.0)
                .rev()
                .find_map(|r| v.runs(r).into_iter().rev().map(|c| (r, c)).find(|&q| q < p))
                .unwrap_or(p),
        }
    }

    /// Move the caret `n` displayed lines, down when positive, keeping the x
    /// the first of a run of such motions started from. `lay` lays a block as
    /// the view shows it.
    pub fn go_lines(
        &mut self,
        t: &Transcript,
        n: i32,
        sheet: &Sheet,
        gs: &mut GlyphSource,
        mut lay: impl FnMut(&Block, &mut GlyphSource) -> LaidBlock,
    ) {
        let Some((mut part, item, sub)) = self.place(t, self.caret.0) else {
            return;
        };
        let Some(b) = self.block(t, part) else {
            return;
        };
        let mut laid = lay(b, gs);
        let Some(mut at) = extent::line_of(&laid, item, sub, self.caret.1) else {
            return;
        };
        let l = &laid.lines[at];
        let x = self.goal.unwrap_or_else(|| {
            let blank = extent::blank_w(l, sheet, gs);
            extent::col_x(l, self.caret.1, blank).0
        });
        let down = n > 0;
        for _ in 0..n.unsigned_abs() {
            let here = |laid: &LaidBlock, part: Part, i: usize| {
                let l = &laid.lines[i];
                self.row_of(t, part, l.src_item, extent::sub_of(l)).is_some()
            };
            let next = if down {
                (at + 1..laid.lines.len()).find(|&i| here(&laid, part, i))
            } else {
                (0..at).rev().find(|&i| here(&laid, part, i))
            };
            if let Some(i) = next {
                at = i;
                continue;
            }
            // Into the next block that shows a line.
            let mut p = part;
            let found = loop {
                p = match self.beside(t, p, down) {
                    Some(p) => p,
                    None => break None,
                };
                let Some(b) = self.block(t, p) else {
                    break None;
                };
                let lb = lay(b, gs);
                let mut lines = 0..lb.lines.len();
                let i = if down {
                    lines.find(|&i| here(&lb, p, i))
                } else {
                    lines.rfind(|&i| here(&lb, p, i))
                };
                if let Some(i) = i {
                    break Some((p, lb, i));
                }
            };
            match found {
                Some((p, lb, i)) => (part, laid, at) = (p, lb, i),
                None => break,
            }
        }
        let l = &laid.lines[at];
        let col = extent::col_at(&laid, at, x);
        if let Some(row) = self.row_of(t, part, l.src_item, extent::sub_of(l)) {
            self.stand(t, (row, col));
            self.goal = Some(x);
        }
    }

    /// The part after `p`, or before it.
    fn beside(&self, t: &Transcript, p: Part, down: bool) -> Option<Part> {
        let n = self.frozen_left(t);
        match (p, down) {
            (Part::Frozen(i), true) if i + 1 < n => Some(Part::Frozen(i + 1)),
            (Part::Frozen(_), true) => Some(Part::Open),
            (Part::Open, true) => Some(Part::Tail),
            (Part::Tail, true) => None,
            (Part::Tail, false) => Some(Part::Open),
            (Part::Open, false) => n.checked_sub(1).map(Part::Frozen),
            (Part::Frozen(i), false) => i.checked_sub(1).map(Part::Frozen),
        }
    }

    /// The text from `lo` to `hi`, both included, one LF between rows. An
    /// image has none, not even an empty line.
    pub fn text(&self, t: &Transcript, lo: Pos, hi: Pos) -> String {
        let v = View { i: self, t };
        let hi = textnav::group_end(&v, hi);
        let mut out = String::new();
        let mut first = true;
        for r in lo.0.max(self.gone(t))..=hi.0.min(self.rows.len().saturating_sub(1)) {
            if v.is_image(r) {
                continue;
            }
            if !core::mem::take(&mut first) {
                out.push('\n');
            }
            let from = if r == lo.0 { lo.1 } else { 0 };
            let to = if r == hi.0 { hi.1 + 1 } else { usize::MAX };
            let text = v.text(r);
            out.extend((from..to.min(text.len())).filter_map(|c| text.at(c)).map(|c| c.0));
        }
        out
    }

    /// What `y` copies: the selection, or the caret's row.
    pub fn yank(&self, t: &Transcript) -> String {
        match self.selection() {
            Some((lo, hi)) => self.text(t, lo, hi),
            None => self.text(t, (self.caret.0, 0), (self.caret.0, View { i: self, t }.len(self.caret.0))),
        }
    }

    /// The object at the caret, else the first on its row: its first and last
    /// column there, its type and its ref.
    pub fn object<'a>(&'a self, t: &'a Transcript) -> Option<(usize, usize, &'a str, &'a str)> {
        let v = View { i: self, t };
        let row = self.caret.0;
        let mut a = self.caret.1;
        if v.obj((row, a)) == 0 {
            a = *v.runs(row).first()?;
        }
        let o = v.obj((row, a));
        while a > 0 && v.obj((row, a - 1)) == o {
            a -= 1;
        }
        let mut z = a;
        while v.obj((row, z + 1)) == o {
            z += 1;
        }
        let (part, _, _) = self.place(t, row)?;
        let obj = self.block(t, part)?.objs.get(o as usize - 1)?;
        Some((a, z, &obj.ty, &obj.refv))
    }

    /// `object` on the screen: the part it is in, and where in that, laid by
    /// `lay` as the view shows it.
    pub fn object_box(
        &self,
        t: &Transcript,
        sheet: &Sheet,
        gs: &mut GlyphSource,
        lay: impl FnOnce(&Block, &mut GlyphSource) -> LaidBlock,
    ) -> Option<(Part, Placed)> {
        let (a, z, ty, refv) = self.object(t)?;
        let (part, item, sub) = self.place(t, self.caret.0)?;
        let laid = lay(self.block(t, part)?, gs);
        let r = extent::bounds(&laid, (item, sub), (a, z + 1), sheet, gs)?;
        Some((part, (r, ty.into(), refv.into())))
    }

    /// The columns of a row the selection covers; past its end when the
    /// selection goes on to the next row.
    pub fn selected(&self, t: &Transcript, row: usize) -> Option<(usize, usize)> {
        let (lo, hi) = self.selection()?;
        if row < lo.0 || row > hi.0 {
            return None;
        }
        let v = View { i: self, t };
        let a = if row == lo.0 { lo.1 } else { 0 };
        let b = if row == hi.0 { textnav::group_end(&v, hi).1 } else { v.len(row) };
        Some((a, b + 1))
    }

    /// The columns the caret covers.
    pub fn caret_cols(&self, t: &Transcript) -> (usize, usize) {
        (self.caret.1, textnav::group_end(&View { i: self, t }, self.caret).1 + 1)
    }

    /// The part of the view the caret is in.
    pub fn caret_part(&self, t: &Transcript) -> Option<Part> {
        self.place(t, self.caret.0).map(|p| p.0)
    }

    /// The displayed line the caret is on, in its part laid as `laid`: its top
    /// and its height.
    pub fn caret_line(&self, t: &Transcript, laid: &LaidBlock, sheet: &Sheet) -> Option<(i32, i32)> {
        let (_, item, sub) = self.place(t, self.caret.0)?;
        Some(extent::line_box(laid, extent::line_of(laid, item, sub, self.caret.1)?, sheet))
    }

    /// Paint the selection, the caret and the mark under an object the caret
    /// is on over `part`, which lies at `y` of a view `h` high as `laid`.
    #[allow(clippy::too_many_arguments)]
    pub fn paint(
        &self,
        t: &Transcript,
        part: Part,
        cart: &mut Cartoon,
        laid: &LaidBlock,
        y: i32,
        h: i32,
        sheet: &Sheet,
        gs: &mut GlyphSource,
    ) {
        let (select, on_select) = DisplayMode::Visual.colors(&sheet.theme);
        let (block, on_block) = DisplayMode::Normal.colors(&sheet.theme);
        let caret = self.caret_cols(t);
        let object = self.object(t).filter(|o| (o.0..=o.1).contains(&self.caret.1));
        for (i, l) in laid.lines.iter().enumerate() {
            let (ly, lh) = extent::line_box(laid, i, sheet);
            if y + ly + lh <= 0 || y + ly >= h {
                continue;
            }
            let Some(row) = self.row_of(t, part, l.src_item, extent::sub_of(l)) else {
                continue;
            };
            if let Some((a, b)) = self.selected(t, row) {
                if let Some(s) = extent::span_on(laid, i, a, b, sheet, gs) {
                    extent::paint_span(cart, laid, y, &s, select, on_select, sheet, gs);
                }
            }
            if row != self.caret.0 {
                continue;
            }
            if let Some(s) = extent::span_on(laid, i, caret.0, caret.1, sheet, gs) {
                if self.anchor.is_some() {
                    extent::outline(cart, y, &s, on_select, sheet);
                } else {
                    extent::paint_span(cart, laid, y, &s, block, on_block, sheet, gs);
                }
            }
            if let Some(s) = object.and_then(|(a, z, ..)| extent::span_on(laid, i, a, z + 1, sheet, gs)) {
                cart.ops.push(Op::Rect {
                    x: s.x,
                    y: y + s.y + s.h - sheet.mark_w,
                    w: s.w as u32,
                    h: sheet.mark_w as u32,
                    color: sheet.accent,
                });
            }
        }
    }
}

/// The distance from the content's bottom at which a view `viewh` high shows
/// the line at `y`, `h` high, of content `content_h` high: `up` where it does
/// already, else the nearest that does.
pub fn follow(up: i32, content_h: i32, viewh: i32, (y, h): (i32, i32)) -> i32 {
    let below = content_h - y - h;
    if below < up {
        below
    } else if below > up + viewh - h {
        below - (viewh - h).max(0)
    } else {
        up
    }

}

/// The rows of a block, as `Item::flat_rows` counts them.
fn push_rows(out: &mut Vec<Row>, block: usize, b: &Block) {
    for (item, it) in b.items.iter().enumerate() {
        for sub in 0..it.flat_rows() {
            out.push(Row { block: block as u32, item: item as u32, sub: sub as u32 });
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::layout::{daylight_sheet, layout_block, sheet_for};
    use crate::transcript::{BlockKind, Line, Style};
    use alloc::format;
    use beacon::wire::{self, Op};
    use libhalcyon::instrument::{Bundle, Profile};

    fn zone(kind: &str, body: impl FnOnce(&mut Vec<u8>)) -> Vec<u8> {
        let mut b = Vec::new();
        wire::open(&mut b, Op::Zone, &[("k", kind)]);
        body(&mut b);
        wire::close(&mut b, Op::Zone);
        b
    }

    fn obj(b: &mut Vec<u8>, refv: &str, text: &str) {
        wire::open(b, Op::Obj, &[("type", "path"), ("ref", refv)]);
        b.extend_from_slice(text.as_bytes());
        wire::close(b, Op::Obj);
    }

    fn table(b: &mut Vec<u8>, rows: &[(&str, &str)]) {
        wire::open(b, Op::Table, &[("cols", "lr"), ("hdr", "1")]);
        for (x, y) in rows {
            wire::open(b, Op::Row, &[]);
            for c in [x, y] {
                wire::open(b, Op::Cell, &[]);
                b.extend_from_slice(c.as_bytes());
                wire::close(b, Op::Cell);
            }
            wire::close(b, Op::Row);
            b.extend_from_slice(b"\n");
        }
        wire::close(b, Op::Table);
    }

    /// A prompt, a document with every kind of row, and a zone still running.
    fn fed(caps: Option<usize>) -> Transcript {
        let pal = libhalcyon::theme::daylight_palette();
        let mut t = match caps {
            Some(blocks) => Transcript::with_caps(pal, blocks, 1 << 20, 10_000),
            None => Transcript::new(pal),
        };
        t.feed(&zone("prompt", |b| b.extend_from_slice(b"$ ls\n")));
        t.feed(&zone("output", |b| {
            obj(b, "/lib/aurora", "aurora");
            b.extend_from_slice(b"  ");
            obj(b, "/lib/ndb", "ndb");
            b.extend_from_slice(b"\nplain line\n");
            table(b, &[("NAME", "SIZE"), ("version", "42")]);
            wire::open(b, Op::Pre, &[]);
            b.extend_from_slice(b"one {\n\n}\n");
            wire::close(b, Op::Pre);
            b.extend_from_slice("cafe\u{301}s, open\n".as_bytes());
        }));
        let mut b = Vec::new();
        wire::open(&mut b, Op::Zone, &[("k", "output")]);
        b.extend_from_slice(b"still running\n");
        t.feed(&b);
        t
    }

    /// What follows the open block: plain lines, as the live grid gives them.
    fn tail(lines: &[&str]) -> Block {
        let pal = libhalcyon::theme::daylight_palette();
        Block {
            id: u64::MAX,
            kind: BlockKind::Foreign,
            continuation: false,
            exit: None,
            cmd: None,
            items: lines
                .iter()
                .map(|l| Item::Line(Line::plain(l.chars().map(|ch| TCell { ch, style: 0 }).collect())))
                .collect(),
            styles: alloc::vec![Style { fg: pal.fg, bg: pal.bg, attrs: 0, em: 0, obj: 0, hdr: 0 }],
            objs: Vec::new(),
            cost: 0,
            annotated_own: false,
        }
    }

    const ROWS: [&str; 12] = [
        "$ ls",
        "aurora  ndb",
        "plain line",
        "NAME  SIZE",
        "version  42",
        "one {",
        "",
        "}",
        "cafe\u{301}s, open",
        "still running",
        "",
        "$ typed",
    ];

    fn inspect(t: &Transcript) -> Inspection {
        Inspection::new(t, tail(&["", "$ typed"]), (1, 0, 7))
    }

    fn row(i: &Inspection, t: &Transcript, r: usize) -> Option<String> {
        i.place(t, r)?;
        let v = View { i, t };
        Some((0..v.len(r)).filter_map(|c| v.at(r, c)).collect())
    }

    #[test]
    fn a_row_is_a_line_a_table_row_or_a_line_of_a_pre() {
        let t = fed(None);
        let i = inspect(&t);
        let rows: Vec<String> = (0..i.row_count()).map(|r| row(&i, &t, r).unwrap()).collect();
        assert_eq!(rows, ROWS);
        assert_eq!(i.history_rows(), 10, "all but the tail's");
        assert_eq!(i.caret(), (11, 7), "where the tail's cursor was");
        for r in 0..i.row_count() {
            let (part, item, sub) = i.place(&t, r).unwrap();
            assert_eq!(i.row_of(&t, part, item, sub), Some(r));
        }
        assert_eq!(i.row_of(&t, Part::Frozen(1), 99, 0), None);
    }

    #[test]
    fn the_whole_text_is_the_rows_with_line_breaks_between() {
        let t = fed(None);
        let mut i = inspect(&t);
        i.go(&t, Motion::Top, 1);
        i.go(&t, Motion::LineStart, 1);
        i.toggle_select();
        i.go(&t, Motion::Bottom, 1);
        i.go(&t, Motion::LineEnd, 1);
        assert_eq!(i.yank(&t), ROWS.join("\n"));
        i.deselect();
        i.go_row(&t, 5);
        i.go(&t, Motion::Right, 3);
        assert_eq!(i.yank(&t), "version  42", "no selection: the caret's row");
    }

    #[test]
    fn what_is_printed_after_entry_is_not_in_the_view() {
        let mut t = fed(None);
        let i = inspect(&t);
        let mut b = Vec::new();
        b.extend_from_slice(b"more of the same zone\n");
        wire::close(&mut b, Op::Zone);
        t.feed(&b);
        t.feed(&zone("prompt", |b| b.extend_from_slice(b"$ next\n")));
        t.feed(&zone("output", |b| b.extend_from_slice(b"new\n")));
        assert!(t.frozen_blocks().len() > 3, "premise: the open block froze and more came");
        let rows: Vec<String> = (0..i.row_count()).map(|r| row(&i, &t, r).unwrap()).collect();
        assert_eq!(rows, ROWS);
        assert_eq!(i.frozen_left(&t), 2);
        assert!(i.block(&t, Part::Frozen(1)).is_some() && i.block(&t, Part::Frozen(2)).is_none());
        assert_eq!(i.row_of(&t, Part::Frozen(2), 0, 0), None, "not taken for the open block's");
    }

    #[test]
    fn a_row_keeps_its_text_until_the_budget_takes_it() {
        for at in 0..ROWS.len() {
            let mut t = fed(Some(3));
            let mut i = inspect(&t);
            i.go_row(&t, at + 1);
            i.toggle_select();
            i.go(&t, Motion::LineEnd, 1);
            let mut said = 0;
            let mut gone = 0;
            for z in 0..6 {
                t.feed(&zone("output", |b| b.extend_from_slice(format!("later {z}\n").as_bytes())));
                for (r, text) in ROWS.iter().enumerate() {
                    if let Some(now) = row(&i, &t, r) {
                        assert_eq!(now, *text, "row {r} after {z}");
                        let (part, item, sub) = i.place(&t, r).unwrap();
                        assert_eq!(i.row_of(&t, part, item, sub), Some(r), "after {z}");
                    } else {
                        gone = gone.max(r + 1);
                    }
                }
                i.settle(&t);
                let lost = i.take_expired();
                if lost {
                    said += 1;
                    assert_eq!(i.caret(), (gone, 0), "the oldest row left");
                    assert_eq!(i.selection(), None);
                }
                assert!(i.caret().0 >= gone);
                i.settle(&t);
                assert!(!i.take_expired(), "said once");
                if at >= gone {
                    assert_eq!(i.yank(&t), ROWS[at], "still selected, after {z}");
                }
            }
            assert_eq!(gone, 9, "premise: both frozen blocks went");
            assert_eq!(i.frozen_left(&t), 0);
            // Row 0 went first, and the caret that moved to row 1 lost that too.
            assert_eq!(said, match at { 0 => 2, 1..=8 => 1, _ => 0 }, "row {at}");
        }
    }

    #[test]
    fn a_selection_with_one_end_gone_is_no_selection() {
        let mut t = fed(Some(3));
        let mut i = inspect(&t);
        i.toggle_select();
        i.go(&t, Motion::Top, 1);
        // The anchor on a row that goes, the caret back on one that stays.
        i.deselect();
        i.toggle_select();
        i.go(&t, Motion::Bottom, 1);
        t.feed(&zone("output", |b| b.extend_from_slice(b"later\n")));
        t.feed(&zone("output", |b| b.extend_from_slice(b"later\n")));
        assert!(i.place(&t, 0).is_none(), "premise: row 0 went");
        let caret = i.caret();
        i.settle(&t);
        assert!(i.take_expired());
        assert_eq!((i.selection(), i.caret()), (None, caret), "the caret had not lost its row");
    }

    #[test]
    fn motions_read_rows_as_lines_of_text() {
        let t = fed(None);
        let mut i = inspect(&t);
        let mut go = |from: Pos, m: Motion, n: usize| {
            i.stand(&t, from);
            assert_eq!(i.caret(), from, "premise");
            i.go(&t, m, n);
            i.caret()
        };
        assert_eq!(go((1, 0), Motion::WordForward, 1), (1, 8), "words, not objects");
        assert_eq!(go((1, 0), Motion::WordForward, 2), (2, 0), "over a row's end");
        assert_eq!(go((4, 0), Motion::WordForward, 1), (4, 9), "over a table's gap");
        assert_eq!(go((4, 9), Motion::WordBack, 1), (4, 0));
        assert_eq!(go((4, 0), Motion::WordEnd, 2), (4, 10));
        assert_eq!(go((8, 0), Motion::WordForward, 1), (8, 6), "an accent does not end a word");
        assert_eq!(go((8, 0), Motion::WordForward, 2), (8, 8));
        assert_eq!(go((8, 0), Motion::LongWordForward, 1), (8, 8));
        assert_eq!(go((8, 0), Motion::Right, 4), (8, 5), "an accent is no place to stand");
        assert_eq!(go((8, 5), Motion::Left, 1), (8, 3));
        assert_eq!(go((2, 0), Motion::Left, 1), (1, 11), "to the end of the row above");
        assert_eq!(go((2, 0), Motion::LineEnd, 1), (2, 10));
        assert_eq!(go((0, 0), Motion::WordBack, 5), (0, 0), "stops at the start");
        assert_eq!(go((11, 0), Motion::WordForward, 9), (11, 7), "and at the end");
        assert_eq!(go((2, 8), Motion::Top, 1), (0, 4), "clamped to a shorter row");
        assert_eq!(go((2, 8), Motion::Bottom, 1), (11, 7));
        assert_eq!(go((8, 0), Motion::WordEnd, 1), (8, 5));
    }

    #[test]
    fn a_word_that_ends_in_an_accent_is_left_behind() {
        let t = fed(None);
        let mut i = Inspection::new(&t, tail(&["cafe\u{301} ole\u{301}"]), (0, 0, 0));
        let mut at = Vec::new();
        for _ in 0..3 {
            i.go(&t, Motion::WordEnd, 1);
            at.push(i.caret().1);
        }
        assert_eq!(at, [3, 8, 10], "each word's last letter, then the end");
    }

    #[test]
    fn go_row_counts_from_the_oldest_row_left() {
        let mut t = fed(Some(3));
        let mut i = inspect(&t);
        i.go_row(&t, 3);
        assert_eq!(i.caret(), (2, 0));
        i.go_row(&t, 9999);
        assert_eq!(i.caret(), (11, 0));
        t.feed(&zone("output", |b| b.extend_from_slice(b"later\n")));
        assert!(i.place(&t, 0).is_none() && i.place(&t, 1).is_some(), "premise: row 0 went");
        i.go_row(&t, 2);
        assert_eq!(i.caret(), (2, 0));
        i.go_row(&t, 1);
        assert_eq!(i.caret(), (1, 0));
        i.go(&t, Motion::WordBack, 1);
        assert_eq!(i.caret(), (1, 0), "nothing before the oldest row");
        i.go(&t, Motion::Left, 1);
        assert_eq!(i.caret(), (1, 0));
    }

    #[test]
    fn objects_are_stepped_by_their_starts_and_opened_from_anywhere_on_them() {
        let t = fed(None);
        let mut i = inspect(&t);
        i.go(&t, Motion::PrevObject, 1);
        assert_eq!(i.caret(), (1, 8));
        assert_eq!(i.object(&t), Some((8, 10, "path", "/lib/ndb")));
        i.go(&t, Motion::PrevObject, 1);
        assert_eq!(i.caret(), (1, 0));
        i.go(&t, Motion::PrevObject, 1);
        assert_eq!(i.caret(), (1, 0), "none before it");
        i.go(&t, Motion::NextObject, 1);
        assert_eq!(i.caret(), (1, 8), "from the start of one to the next");
        i.go(&t, Motion::LineStart, 1);
        i.go(&t, Motion::Right, 3);
        assert_eq!(i.object(&t), Some((0, 5, "path", "/lib/aurora")), "from its middle");
        i.go(&t, Motion::NextObject, 1);
        assert_eq!(i.caret(), (1, 8));
        i.go(&t, Motion::Right, 1);
        i.go(&t, Motion::PrevObject, 1);
        assert_eq!(i.caret(), (1, 8), "back to the start of the one it is in");
        i.go(&t, Motion::NextObject, 1);
        assert_eq!(i.caret(), (1, 8), "none after it");
        i.go(&t, Motion::Left, 1);
        assert_eq!(i.object(&t).map(|o| o.3), Some("/lib/aurora"), "between them: the row's first");
        i.go(&t, Motion::LineStart, 1);
        i.go_row(&t, 3);
        assert_eq!(i.object(&t), None);
    }

    #[test]
    fn a_selection_covers_whole_rows_between_its_ends() {
        let t = fed(None);
        let mut i = inspect(&t);
        assert_eq!(i.selected(&t, 11), None);
        i.go_row(&t, 2);
        i.go(&t, Motion::Right, 8);
        i.toggle_select();
        i.go_row(&t, 9);
        i.go(&t, Motion::Right, 3);
        assert_eq!(i.selection(), Some(((1, 8), (8, 3))));
        assert_eq!(i.selected(&t, 0), None);
        assert_eq!(i.selected(&t, 1), Some((8, 12)), "with its line break");
        assert_eq!(i.selected(&t, 6), Some((0, 1)), "an empty row's too");
        assert_eq!(i.selected(&t, 8), Some((0, 5)), "with the accent drawn on the last one");
        assert_eq!(i.selected(&t, 9), None);
        assert_eq!(i.caret_cols(&t), (3, 5));
        assert_eq!(
            i.yank(&t),
            "ndb\nplain line\nNAME  SIZE\nversion  42\none {\n\n}\ncafe\u{301}"
        );
        // The same from the other end.
        i.deselect();
        i.toggle_select();
        i.go_row(&t, 2);
        i.go(&t, Motion::Right, 8);
        assert_eq!(i.selection(), Some(((1, 8), (8, 3))));
        i.toggle_select();
        assert_eq!(i.selection(), None);
    }

    #[test]
    fn an_image_has_a_place_and_no_text() {
        let mut t = Transcript::new(libhalcyon::theme::daylight_palette());
        t.feed(&zone("output", |b| b.extend_from_slice(b"before\n")));
        assert!(t.inject_image(4, 4, alloc::vec![0; 16]));
        t.feed(&zone("output", |b| b.extend_from_slice(b"after\n")));
        let mut i = inspect(&t);
        i.go(&t, Motion::Top, 1);
        i.go(&t, Motion::LineStart, 1);
        i.toggle_select();
        i.go(&t, Motion::Right, 7);
        assert_eq!(i.caret(), (1, 0), "on it");
        i.go(&t, Motion::Right, 1);
        i.go(&t, Motion::LineEnd, 1);
        assert_eq!(i.yank(&t), "before\nafter");
    }

    fn sheets() -> [Sheet; 2] {
        [daylight_sheet(100), sheet_for(&Bundle::builtin(Profile::Instrument), 100, 1280)]
    }

    /// From every place, `n` lines down and `n` back up is where it began:
    /// the x is kept over shorter lines. And each step is to the very next
    /// line shown, across blocks, wrapped rows and rules.
    #[test]
    fn displayed_lines_are_walked_one_by_one_with_the_x_kept() {
        let mut t = fed(None);
        t.feed(b"a line long enough to be wrapped at this width, more than once if it can be\n");
        let mut gs = GlyphSource::new_vendored(512);
        for sheet in sheets().iter() {
            let i = &mut inspect(&t);
            let lay = |b: &Block, gs: &mut GlyphSource| layout_block(b, 230, sheet, gs);
            // Every line shown, top to bottom.
            let mut lines = Vec::new();
            for part in [Part::Frozen(0), Part::Frozen(1), Part::Open, Part::Tail] {
                let laid = lay(i.block(&t, part).unwrap(), &mut gs);
                for (n, l) in laid.lines.iter().enumerate() {
                    if let Some(r) = i.row_of(&t, part, l.src_item, extent::sub_of(l)) {
                        lines.push((part, n, r));
                    }
                }
            }
            assert!(lines.len() > ROWS.len() + 2, "premise: something wrapped");
            let shown = |i: &Inspection, gs: &mut GlyphSource| {
                let (part, item, sub) = i.place(&t, i.caret().0).unwrap();
                let laid = lay(i.block(&t, part).unwrap(), gs);
                let n = extent::line_of(&laid, item, sub, i.caret().1).unwrap();
                lines.iter().position(|&l| l == (part, n, i.caret().0)).unwrap()
            };
            for r in 0..i.row_count() {
                let len = View { i, t: &t }.len(r);
                for c in 0..=len {
                    i.stand(&t, (r, c));
                    let from = i.caret();
                    let at = shown(i, &mut gs);
                    for n in 1..lines.len() + 2 {
                        i.goal = None;
                        i.stand(&t, from);
                        i.go_lines(&t, n as i32, sheet, &mut gs, lay);
                        assert_eq!(shown(i, &mut gs), (at + n).min(lines.len() - 1), "{from:?} down {n}");
                        if at + n < lines.len() {
                            i.go_lines(&t, -(n as i32), sheet, &mut gs, lay);
                            assert_eq!(i.caret(), from, "down {n} and back");
                        }
                    }
                    i.goal = None;
                    i.stand(&t, from);
                    i.go_lines(&t, -99, sheet, &mut gs, lay);
                    assert_eq!(shown(i, &mut gs), 0, "{from:?} up to the first");
                }
            }
        }
    }

    /// The boxes filled in `color` when every part is painted, one under the
    /// other from `y`, in a view `h` high.
    fn painted(i: &Inspection, t: &Transcript, w: i32, (mut y, h): (i32, i32), sheet: &Sheet, gs: &mut GlyphSource, color: u32) -> Vec<(i32, i32, i32, i32)> {
        let mut cart = Cartoon::new();
        for part in (0..i.frozen_left(t)).map(Part::Frozen).chain([Part::Open, Part::Tail]) {
            let laid = layout_block(i.block(t, part).unwrap(), w, sheet, gs);
            i.paint(t, part, &mut cart, &laid, y, h, sheet, gs);
            y += laid.height;
        }
        cart.ops
            .iter()
            .filter_map(|o| match *o {
                cartoon::Op::Rect { x, y, w, h, color: c } if c == color => Some((x, y, w as i32, h as i32)),
                _ => None,
            })
            // The mark under an object has NOR's colour.
            .filter(|r| r.3 != sheet.mark_w)
            .collect()
    }

    #[test]
    fn every_place_shows_its_caret_once() {
        let mut t = fed(None);
        t.feed(b"a line long enough to be wrapped at this width, more than once if it can be\n");
        t.inject_image(3, 3, alloc::vec![0; 9]);
        let mut gs = GlyphSource::new_vendored(512);
        for sheet in sheets().iter() {
            let i = &mut inspect(&t);
            let ((nor, _), (vis, edge)) = (DisplayMode::Normal.colors(&sheet.theme), DisplayMode::Visual.colors(&sheet.theme));
            let mut last = None;
            for r in 0..i.row_count() {
                for c in 0..=(View { i, t: &t }.len(r)) {
                    i.stand(&t, (r, c));
                    if i.caret() != (r, c) {
                        continue;
                    }
                    let is_image = View { i, t: &t }.is_image(r);
                    let fill = painted(i, &t, 230, (0, 9999), sheet, &mut gs, nor);
                    assert_eq!(fill.len(), if is_image { 4 } else { 1 }, "{r} {c}");
                    let (x, y, w, h) = fill[0];
                    assert!(w > 0 && h > 0);
                    // Down the page, and along a line.
                    if let Some((ly, lx)) = last.filter(|_| !is_image) {
                        assert!(y > ly || (y == ly && x > lx), "{r} {c}: {fill:?} after {ly} {lx}");
                    }
                    last = Some((y, x));
                    // Selecting, the same place in an outline over the fill.
                    i.toggle_select();
                    let fills = painted(i, &t, 230, (0, 9999), sheet, &mut gs, vis);
                    assert_eq!(fills.len(), fill.len(), "{r} {c}");
                    assert_eq!(fills[0], fill[0]);
                    let frame = painted(i, &t, 230, (0, 9999), sheet, &mut gs, edge);
                    assert_eq!(frame.len(), 4, "{r} {c}");
                    assert!(frame.iter().all(|f| f.2 == w || f.3 == h || is_image));
                    assert!(painted(i, &t, 230, (0, 9999), sheet, &mut gs, nor).is_empty());
                    i.deselect();
                }
            }
        }
    }

    #[test]
    fn a_selection_fills_every_line_it_covers_and_only_what_is_in_view() {
        let mut t = fed(None);
        t.feed(b"a line long enough to be wrapped at this width, more than once if it can be\n");
        let mut gs = GlyphSource::new_vendored(512);
        for sheet in sheets().iter() {
            let i = &mut inspect(&t);
            let vis = DisplayMode::Visual.colors(&sheet.theme).0;
            i.go(&t, Motion::Top, 1);
            i.go(&t, Motion::LineStart, 1);
            i.toggle_select();
            i.go(&t, Motion::Bottom, 1);
            let all = painted(i, &t, 230, (0, 9999), sheet, &mut gs, vis);
            let mut lines = 0;
            for part in [Part::Frozen(0), Part::Frozen(1), Part::Open, Part::Tail] {
                let laid = layout_block(i.block(&t, part).unwrap(), 230, sheet, &mut gs);
                lines += laid.lines.iter().filter(|l| i.row_of(&t, part, l.src_item, extent::sub_of(l)).is_some()).count();
            }
            assert_eq!(all.len(), lines);
            assert!(all.windows(2).all(|p| p[0].1 + p[0].3 <= p[1].1), "one under the other: {all:?}");
            // A view of the same from 40 px further down, and 60 high.
            let seen: Vec<_> = all
                .iter()
                .map(|&(x, y, w, h)| (x, y - 40, w, h))
                .filter(|r| r.1 + r.3 > 0 && r.1 < 60)
                .collect();
            assert!(seen.len() > 1 && seen.len() < all.len(), "premise");
            assert_eq!(painted(i, &t, 230, (-40, 60), sheet, &mut gs, vis), seen);
        }
    }

    #[test]
    fn a_view_follows_a_line_no_further_than_it_must() {
        // 1000 of content, 100 of it seen; `up` counts from the bottom.
        let f = |up, y, h| follow(up, 1000, 100, (y, h));
        assert_eq!(f(0, 900, 20), 0, "the top line of the view");
        assert_eq!(f(0, 980, 20), 0, "the bottom one");
        assert_eq!(f(0, 899, 20), 1, "one above it");
        assert_eq!(f(300, 700, 20), 280, "below");
        assert_eq!(f(300, 100, 20), 800, "far above: the line at the top");
        // A line higher than the view shows its end, and stays.
        assert_eq!(f(0, 500, 150), 350);
        assert_eq!(f(350, 500, 150), 350);
        assert_eq!(f(900, 500, 150), 350);
    }

    #[test]
    fn a_sideways_motion_forgets_the_kept_x() {
        let t = fed(None);
        let mut gs = GlyphSource::new_vendored(256);
        let sheet = &sheets()[0];
        let lay = |b: &Block, gs: &mut GlyphSource| layout_block(b, 600, sheet, gs);
        let mut i = inspect(&t);
        i.go_row(&t, 5);
        i.go(&t, Motion::LineEnd, 1);
        i.go_lines(&t, 2, sheet, &mut gs, lay);
        assert_eq!(i.caret(), (6, 0), "an empty row");
        i.go(&t, Motion::LineStart, 1);
        i.go_lines(&t, 1, sheet, &mut gs, lay);
        assert_eq!(i.caret(), (7, 0), "from the row's start, not the x two rows up");
    }

    #[test]
    fn an_empty_view_has_one_place() {
        let t = Transcript::new(libhalcyon::theme::daylight_palette());
        let mut i = Inspection::new(&t, tail(&[]), (0, 0, 0));
        let mut gs = GlyphSource::new_vendored(64);
        let sheet = &sheets()[0];
        for m in [Motion::Left, Motion::Right, Motion::WordForward, Motion::WordEnd, Motion::WordBack,
            Motion::LineEnd, Motion::Top, Motion::Bottom, Motion::NextObject, Motion::PrevObject] {
            i.go(&t, m, 3);
            assert_eq!(i.caret(), (0, 0));
        }
        i.go_row(&t, 4);
        i.go_lines(&t, 2, sheet, &mut gs, |b, gs| layout_block(b, 300, sheet, gs));
        i.toggle_select();
        i.settle(&t);
        assert_eq!((i.caret(), i.yank(&t).as_str(), i.take_expired()), ((0, 0), "", false));
        assert_eq!(i.object(&t), None);
        assert_eq!(i.selected(&t, 0), Some((0, 1)));
    }

    #[test]
    fn the_copies_are_counted_and_follow_a_theme() {
        let t = fed(None);
        let bare = Inspection::new(&t, tail(&[]), (0, 0, 0)).cost();
        let more = Inspection::new(&t, tail(&["0123456789".repeat(40).as_str()]), (0, 0, 0)).cost();
        assert!(more >= bare + 400 * core::mem::size_of::<TCell>(), "{bare} {more}");
        let mut i = inspect(&t);
        let old = libhalcyon::theme::daylight_palette();
        let mut new = old;
        new.fg = 0xff01_0203;
        i.remap_palette(old, new);
        for part in [Part::Open, Part::Tail] {
            assert!(i.block(&t, part).unwrap().styles.iter().all(|s| s.fg != old.fg), "{part:?}");
        }
    }
}

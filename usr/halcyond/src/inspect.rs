// halcyond::inspect -- the text a reader moves through in NOR and VIS
// (docs/HALCYON-INTERACTION-TRANSCRIPT.md).
//
// Entering NOR freezes the view: a still copy of the transcript
// (`Transcript::still`) and, behind it, of what follows its open block (a
// tile's live grid, the console's pending line). Output goes on into the
// transcript and is not in the view. So a row's place in the list made at
// entry never changes, and a position is a (row, column) in it. Every `t` here
// is the still copy, which the host keeps.
//
// Only the transcript's budget takes anything away, whole blocks from the
// front, and the host takes them from the still copy too: the rows below
// `gone` have no text any more.

use alloc::string::String;
use alloc::vec::Vec;

use textnav::{Lines, REST};
pub use textnav::Pos;

use cartoon::{Canvas, Op};

use crate::aside::{self, Room};
use crate::extent;
use crate::find::{Scan, Step};
use crate::input::{Act, Keys, MOD_ALT};
use crate::layout::{LaidBlock, Sheet, View as Kept};
use crate::menu::Placed;
use crate::modeview::DisplayMode;
use crate::raster::GlyphSource;
use crate::transcript::{Block, Item, TCell, Transcript};
use libhalcyon::interaction_wire::Failure;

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

/// A layout to make of a part of the view, as its host shows it: of its block
/// the lines in `view`, and those of `row` wherever they are.
pub struct Want<'a> {
    pub part: Part,
    pub block: &'a Block,
    pub view: Kept,
    pub row: Option<(usize, usize)>,
}

/// A displayed line: its part, its row there, and its first column.
type Line = (Part, (usize, usize), usize);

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

/// The frame keys of the last two parts; a frozen block's is its id.
pub const OPEN_KEY: u64 = u64::MAX;
pub const TAIL_KEY: u64 = u64::MAX - 1;

/// What a mouse selects by.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Unit {
    Char,
    Word,
    Line,
}

/// The longest search text, in bytes.
pub const QUERY_MAX: usize = 4096;
/// The characters a search reads before the loop it runs in goes round again.
const SLICE: usize = 1 << 16;

/// Something for the bar to say.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Note {
    /// The budget dropped something the reader held.
    Expired,
    /// A key that edits, and this text cannot be edited.
    ReadOnly,
    NoMatch,
    /// The search went on from the other end of the text.
    Wrapped,
    /// `n` or `N`, and nothing has been searched for.
    NoSearch,
    /// The search text is as long as it can be.
    QueryFull,
    /// `y` or `p` in a tile, which has no way to the prompt but the session's
    /// clipboard.
    SpaceY,
    SpaceP,
    NoClipboard,
    /// What a copy would take has no text, or more than a clipboard holds, or
    /// control characters.
    NoText,
    TooMuch,
    NotText,
    Copied,
    NotCopied,
    /// Nothing in the tile takes a paste: a full-screen program has the
    /// screen, a command runs, or the shell has ended.
    NoPrompt,
    /// Nor, for the same reasons, an object's verb.
    NoRun,
    /// There is no memory for a still copy, so nothing is inspected.
    NoMemory,
}

impl Note {
    /// The words, and whether they say that something was not done.
    pub fn words(self) -> (&'static str, bool) {
        match self {
            Note::Expired => ("HISTORY EXPIRED", true),
            Note::ReadOnly => ("READ ONLY", true),
            Note::NoMatch => ("NO MATCH", true),
            Note::Wrapped => ("SEARCH WRAPPED", false),
            Note::NoSearch => ("NO SEARCH YET", true),
            Note::QueryFull => ("A SEARCH TAKES 4096 BYTES", true),
            Note::SpaceY => ("SPACE Y COPIES TO THE CLIPBOARD", true),
            Note::SpaceP => ("SPACE P PASTES THE CLIPBOARD", true),
            Note::NoClipboard => ("NO CLIPBOARD IN THIS SESSION", true),
            Note::NoText => ("NO TEXT TO COPY", true),
            Note::TooMuch => ("A COPY TAKES 1 MIB", true),
            Note::NotText => ("NOT PLAIN TEXT, NOT COPIED", true),
            Note::Copied => ("COPIED", false),
            Note::NotCopied => ("NOT COPIED", true),
            Note::NoPrompt => ("NO PROMPT TO PASTE AT", true),
            Note::NoRun => ("NO PROMPT TO RUN AT", true),
            Note::NoMemory => ("NO MEMORY TO READ THE HISTORY", true),
        }
    }

    /// How a copy to the session clipboard ended.
    pub fn of_copy(r: Result<u64, Failure>) -> Note {
        match r {
            Ok(_) => Note::Copied,
            Err(Failure::TooLarge) => Note::TooMuch,
            Err(Failure::Invalid) => Note::NotText,
            Err(_) => Note::NotCopied,
        }
    }
}

/// Where a search text was asked for: what giving it up goes back to.
#[derive(Clone, Copy)]
struct Home {
    caret: Pos,
    goal: Option<i32>,
    scroll: i32,
    /// The view had still to go to the caret.
    leads: bool,
    shape: Option<Shape>,
}

/// What a view is laid by: its width, how much of its height shows, and what tells one height
/// of its text from another. What the budget drops from its front changes none of them.
pub type Shape = (i32, i32, i32);

/// A search text being typed.
struct Ask {
    text: String,
    home: Home,
    /// What the text typed so far leads to.
    note: Option<Note>,
}

/// A search on its way.
struct Find {
    scan: Scan,
    /// Matches still to go, and passed.
    left: usize,
    passed: usize,
    first: Option<Pos>,
    wrapped: bool,
    /// Where the caret goes when there is none; where it is without.
    home: Option<Home>,
}

pub struct Inspection {
    rows: Vec<Row>,
    /// The transcript's counts of what it had dropped, at entry.
    first_block: u64,
    first_row: u64,
    /// How many of its frozen blocks are in the view, and their rows.
    frozen: usize,
    frozen_rows: usize,
    /// What followed the open block.
    tail: Block,
    /// It began over a full-screen program's own screen.
    pub app: bool,
    /// The count and the prefix typed so far.
    pub keys: Keys,
    caret: Pos,
    anchor: Option<Pos>,
    /// The two ends of the selection a copy was made of, the caret's second,
    /// until the reader does something else.
    given: Option<(Pos, Pos)>,
    /// The x a vertical motion started from, kept while they follow each other.
    goal: Option<i32>,
    /// What nobody has said yet.
    note: Option<Note>,
    ask: Option<Ask>,
    find: Option<Find>,
    /// What `n` and `N` look for.
    pub query: String,
    /// The scroll position as last shown, and one to go back to.
    scroll: i32,
    back_to: Option<i32>,
    /// The reader moved the caret since the view was shown.
    leads: bool,
    /// The reader moved the view since then.
    turned: bool,
    /// No frame has shown it yet.
    enters: bool,
    /// How it was laid for the last frame.
    shape: Option<Shape>,
}

/// One row's text.
enum Text<'a> {
    Cells(&'a [TCell]),
    /// A table row as it stood on the terminal: each cell at its source
    /// column, blanks between.
    Table(&'a [Vec<TCell>], &'a [usize]),
    None,
}

/// A cell's character, or that it has none, and its style.
fn said(c: &TCell) -> (char, Option<u16>) {
    (if c.rest { REST } else { c.ch }, Some(c.style))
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
                cells.last().zip(starts.last()).map_or(0, |(c, s)| s + c.len())
            }
            Text::None => 0,
        }
    }

    /// The character at `col` and its style; a blank between cells has none.
    fn at(&self, col: usize) -> Option<(char, Option<u16>)> {
        match self {
            Text::Cells(c) => c.get(col).map(said),
            Text::Table(cells, starts) => {
                // The last cell that starts at or before it: they stand in
                // order, apart.
                let n = starts.partition_point(|&s| s <= col);
                let hit = n.checked_sub(1).and_then(|n| cells.get(n)?.get(col - starts[n]));
                match hit {
                    Some(c) => Some(said(c)),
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

    /// Where the object runs on a row begin, those from `from` up to `to`: at
    /// the first character of its own that a run has, as an accent or a column
    /// that a wide glyph left over is part of what stands before the run; or
    /// at its first column if it has none. Read as they are asked for: a count
    /// of steps over them reads the row once, not once for each.
    fn runs(&self, row: usize, from: usize, to: usize) -> impl DoubleEndedIterator<Item = usize> + '_ {
        let place = self.i.place(self.t, row);
        let block = place.and_then(|(part, item, sub)| Some((self.i.block(self.t, part)?, item, sub)));
        let n = match block {
            Some((b, item, sub)) if !b.objs.is_empty() => Text::of(b, item, sub).len(),
            _ => 0,
        };
        let joins = move |c: usize| self.at(row, c).is_some_and(textnav::joins);
        (from.min(n)..to.min(n)).filter(move |&c| {
            let o = self.obj((row, c));
            if o == 0 {
                return false;
            }
            let mine = |c: &usize| self.obj((row, *c)) == o;
            if joins(c) {
                // Nothing before it in its run, and nothing but its like after.
                (c == 0 || !mine(&(c - 1))) && (c..n).take_while(mine).all(joins)
            } else {
                (0..c).rev().take_while(mine).all(joins)
            }
        })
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

/// The list of a view's rows, before there are any: the longest that a reader has.
#[derive(Default)]
pub struct Rows(Vec<Row>);

impl Rows {
    /// Room for a reader's copy of `t`, which takes `cost` bytes with the list of its rows and of `more`
    /// behind them (`aside::for_reader`). Without room for all of it, for the rest beside a list
    /// that the heap has free: the last reader's, when something behind it kept that in the heap. Only
    /// then, and it is the heap's already, so a no costs nobody anything.
    pub fn for_reader(t: &Transcript, more: usize, cost: usize) -> Option<(Rows, Room)> {
        if let Some(room) = aside::for_reader(cost) {
            return Some((Rows::default(), room));
        }
        let rows = Rows(aside::at_hand(rows_of(t) + more)?);
        let room = aside::for_reader(cost - rows.bytes())?;
        Some((rows, room))
    }

    pub fn bytes(&self) -> usize {
        self.0.capacity() * core::mem::size_of::<Row>()
    }
}

fn rows_of(t: &Transcript) -> usize {
    t.frozen_blocks().iter().chain([t.open_block()]).map(Block::flat_rows).sum()
}

impl Inspection {
    /// The view of `t`, a still copy, followed by `tail`, the caret at column
    /// `col` of line `sub` of the tail's item `item` (its last row when there
    /// is none such).
    pub fn new(t: &Transcript, tail: Block, at: (usize, usize, usize)) -> Inspection {
        Inspection::with(Rows::default(), t, tail, at)
    }

    /// The same, with the list that there is for its rows.
    pub fn with(Rows(mut rows): Rows, t: &Transcript, tail: Block, (item, sub, col): (usize, usize, usize)) -> Inspection {
        let frozen = t.frozen_blocks().len();
        rows.reserve_exact(rows_of(t) + tail.flat_rows());
        let mut i = Inspection {
            rows,
            first_block: t.blocks_dropped(),
            first_row: t.rows_dropped(),
            frozen,
            frozen_rows: 0,
            tail,
            app: false,
            keys: Keys::default(),
            caret: (0, 0),
            anchor: None,
            given: None,
            goal: None,
            note: None,
            ask: None,
            find: None,
            query: String::new(),
            scroll: 0,
            back_to: None,
            leads: false,
            turned: false,
            enters: true,
            shape: None,
        };
        for (n, b) in t.frozen_blocks().iter().enumerate() {
            push_rows(&mut i.rows, n, b);
        }
        i.frozen_rows = i.rows.len();
        push_rows(&mut i.rows, frozen, t.open_block());
        push_rows(&mut i.rows, frozen + 1, &i.tail);
        let row = i.row_of(t, Part::Tail, item, sub).unwrap_or(i.rows.len().saturating_sub(1));
        i.stand(t, (row, col));
        i.leads = false;
        i
    }

    /// What it is a view of was last shown `up` from its bottom.
    pub fn begins(&mut self, up: i32) {
        self.scroll = up;
    }

    /// How far from its bottom the view was when it was last shown.
    pub fn up(&self) -> i32 {
        self.scroll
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
            Part::Open => Some(t.open_block()),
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

    /// A part's frame key.
    pub fn key_of(&self, t: &Transcript, part: Part) -> Option<u64> {
        match part {
            Part::Frozen(_) => self.block(t, part).map(|b| b.id),
            Part::Open => Some(OPEN_KEY),
            Part::Tail => Some(TAIL_KEY),
        }
    }

    /// The part with a frame key, the inverse of `key_of`.
    pub fn part_of(&self, t: &Transcript, key: u64) -> Option<Part> {
        match key {
            OPEN_KEY => Some(Part::Open),
            TAIL_KEY => Some(Part::Tail),
            // An image freezes in front of the open block, whose id is lower.
            _ => t.frozen_blocks().iter().position(|b| b.id == key).map(Part::Frozen),
        }
    }

    /// The place at a point of the screen, where `frame` has each block's key,
    /// top and height: on the nearest line there is.
    pub fn pos_at(
        &self,
        t: &Transcript,
        frame: &[(u64, i32, i32)],
        (x, y): (i32, i32),
        sheet: &Sheet,
        gs: &mut GlyphSource,
        mut lay: impl FnMut(Want<'_>, &mut GlyphSource) -> LaidBlock,
    ) -> Option<Pos> {
        let away = |y: i32, top: i32, h: i32| (top - y).max(y - (top + h - 1)).max(0);
        let mut near: Vec<(i32, u64, i32, i32)> = frame.iter().map(|&(k, top, h)| (away(y, top, h), k, top, h)).collect();
        near.sort_by_key(|n| n.0);
        // The nearest block may show no line at all, and the space between the lines
        // of two is in one of them.
        let mut best: Option<(i32, Pos)> = None;
        for (far, key, top, h) in near {
            if best.is_some_and(|b| b.0 <= far) {
                break;
            }
            let Some(part) = self.part_of(t, key) else {
                continue;
            };
            let Some(block) = self.block(t, part) else {
                continue;
            };
            let y = y - top;
            let mut reach = far.saturating_add(line_h(sheet));
            loop {
                let (from, to) = (y.saturating_sub(reach), y.saturating_add(reach));
                let laid = lay(Want { part, block, view: Kept::Rows(from, to), row: None }, gs);
                let found = (0..extent::lines(&laid))
                    .filter_map(|i| {
                        let (item, sub) = extent::row_on(&laid, i);
                        let (ly, lh) = extent::line_box(&laid, i, sheet);
                        Some((away(y, ly, lh), i, self.row_of(t, part, item, sub)?))
                    })
                    .min_by_key(|n| n.0);
                // One that is further away than all that was kept may not be the nearest.
                let all = from <= 0 && to > h;
                if let Some((d, i, row)) = found.filter(|n| all || n.0 < reach) {
                    if best.is_none_or(|b| d < b.0) {
                        best = Some((d, (row, extent::col_at(&laid, i, x))));
                    }
                    break;
                }
                if all {
                    break;
                }
                reach = reach.saturating_mul(2);
            }
        }
        best.map(|b| b.1)
    }

    /// The bytes that a view of `t` and of `more` rows behind it takes, and a
    /// still copy of `t` with it.
    pub fn cost_of(t: &Transcript, more: usize) -> usize {
        (rows_of(t) + more) * core::mem::size_of::<Row>() + t.still_bytes()
    }

    /// The bytes this view and the still copy `t` hold beside the transcript
    /// that goes on, before that changes.
    pub fn cost(&self, t: &Transcript) -> usize {
        core::mem::size_of_val(&self.rows[..]) + self.tail.footprint() + t.still_bytes()
    }

    /// The tail follows the palette (a theme change), as the still copy does.
    pub fn remap_palette(&mut self, old: vt::Palette, new: vt::Palette) {
        self.tail.remap_palette(old, new);
    }

    pub fn tail(&self) -> &Block {
        &self.tail
    }

    pub fn row_count(&self) -> usize {
        self.rows.len()
    }

    /// How many of the rows are the transcript's, not the tail's.
    pub fn history_rows(&self) -> usize {
        self.rows.len() - self.tail.flat_rows()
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

    /// A copy was made of the selection, which goes with it.
    pub fn gave(&mut self) {
        self.given = self.anchor.map(|a| (a, self.caret));
        self.deselect();
    }

    /// Whether the clipboard took it. If not the selection is there again,
    /// unless the reader has gone on; whether it is.
    pub fn taken(&mut self, taken: bool) -> bool {
        // A key and a mouse selection both forget it, so nothing else is
        // selected; history that went has moved the caret.
        let back = self.given.take().filter(|g| !taken && self.caret == g.1);
        self.anchor = back.map(|g| g.0).or(self.anchor);
        back.is_some()
    }

    /// A search text being typed is given up, the view staying where it is.
    fn hush(&mut self) {
        self.ask = None;
        self.find = None;
        self.given = None;
    }

    /// A click at `p`: the caret goes there, and nothing is selected.
    pub fn click(&mut self, t: &Transcript, p: Pos) {
        self.hush();
        self.anchor = None;
        self.goal = None;
        self.stand(t, p);
    }

    /// Select from the character, word or line at `from` to the one at `to`,
    /// both whole, the caret at the end that moves.
    pub fn select(&mut self, t: &Transcript, from: Pos, to: Pos, unit: Unit) {
        self.hush();
        let v = View { i: self, t };
        let whole = |p: Pos| match unit {
            Unit::Char => (p, p),
            Unit::Word => textnav::word_span(&v, p).unwrap_or((p, p)),
            Unit::Line => ((p.0, 0), (p.0, v.len(p.0).saturating_sub(1))),
        };
        let (a, b) = (whole(from), whole(to));
        let (still, moves) = if to < from { (a.1, b.0) } else { (a.0, b.1) };
        self.goal = None;
        self.stand(t, still);
        self.anchor = Some(self.caret);
        self.stand(t, moves);
    }

    /// Move the caret `n` displayed lines, down when positive, to what is at
    /// `x` there, and say where that is.
    pub fn go_on(
        &mut self,
        t: &Transcript,
        n: i32,
        x: i32,
        sheet: &Sheet,
        gs: &mut GlyphSource,
        lay: impl FnMut(Want<'_>, &mut GlyphSource) -> LaidBlock,
    ) -> Pos {
        self.goal = Some(x);
        self.go_lines(t, n, sheet, gs, lay);
        self.caret
    }

    /// Put the caret at `p`, or the nearest place in the view a caret can be.
    fn stand(&mut self, t: &Transcript, p: Pos) {
        let v = View { i: self, t };
        let row = p.0.min(self.rows.len().saturating_sub(1)).max(self.gone(t));
        let col = if row == p.0 { p.1.min(v.len(row)) } else { 0 };
        self.caret = textnav::group_start(&v, (row, col));
        self.leads = true;
    }

    /// Let go of what the budget has dropped since the last look: the caret
    /// moves to the oldest row left, and a selection with an end that went is
    /// no selection.
    pub fn settle(&mut self, t: &Transcript) {
        let gone = self.gone(t);
        if self.caret.0 < gone || self.anchor.is_some_and(|a| a.0 < gone) {
            self.anchor = None;
            self.note = Some(Note::Expired);
            if self.caret.0 < gone {
                self.goal = None;
                self.stand(t, (gone, 0));
            }
        }
    }

    /// What there is to say that has not been said.
    pub fn take_note(&mut self) -> Option<Note> {
        self.note.take()
    }

    /// Of a search text being typed, where it is typed; the loss of what the
    /// reader held is not talked over.
    pub fn say(&mut self, n: Note) {
        match &mut self.ask {
            Some(a) => a.note = Some(n),
            None if self.note != Some(Note::Expired) => self.note = Some(n),
            None => {}
        }
    }

    pub fn mode(&self) -> DisplayMode {
        match (&self.ask, self.anchor) {
            (Some(_), _) => DisplayMode::Command,
            (None, Some(_)) => DisplayMode::Visual,
            (None, None) => DisplayMode::Normal,
        }
    }

    /// The search text being typed, and what there is to say of it.
    pub fn asking(&self) -> Option<(&str, Option<Note>)> {
        self.ask.as_ref().map(|a| (a.text.as_str(), a.note))
    }

    /// The view is about to be shown `up` from its bottom.
    pub fn show(&mut self, t: &Transcript, up: &mut i32) {
        self.settle(t);
        if let Some(back) = self.back_to.take() {
            *up = back.saturating_add(self.turned(*up));
            self.scroll = back;
        }
    }

    /// It was shown so, laid like this: the view has gone to the caret, or that to the view.
    pub fn shown(&mut self, up: i32, shape: Shape) {
        self.leads = false;
        self.turned = false;
        self.enters = false;
        self.scroll = up;
        self.shape = Some(shape);
    }

    /// The reader moved the view. Of a caret that was moved too, the next frame
    /// shows what one for each would: the view goes to that, by what it was moved
    /// from there, and then the caret comes along.
    pub fn view_moved(&mut self) {
        self.turned = true;
    }

    /// How far, if it is to be shown `up` from its bottom now.
    pub fn turned(&self, up: i32) -> i32 {
        if self.turned { up.saturating_sub(self.scroll) } else { 0 }
    }

    /// Whether the view goes where the caret is in a frame that is laid like this. If it is
    /// laid otherwise than the last it does, unless the reader moves it with that: another
    /// width, a lower tile or a picture that has gone moves nobody's caret, and no end of a
    /// selection.
    pub fn leads(&self, shape: Shape) -> bool {
        self.leads || !self.turned && self.shape.is_some_and(|was| was != shape)
    }

    /// Whether the caret goes where the view is (`come_along`): when the reader has moved
    /// that, and where they begin to read in it.
    pub fn follows(&self) -> bool {
        self.turned || self.enters && !self.leads
    }

    /// The view is shown where the reader took it, `frame` as `pos_at` has it,
    /// between `top` and `end`. The caret stays on its line while that shows
    /// whole, or fills the view, and else goes to the first line that does, at
    /// the x it goes by: a selection grows and shrinks with it.
    pub fn come_along(
        &mut self,
        t: &Transcript,
        frame: &[(u64, i32, i32)],
        (top, end): (i32, i32),
        sheet: &Sheet,
        gs: &mut GlyphSource,
        mut lay: impl FnMut(Want<'_>, &mut GlyphSource) -> LaidBlock,
    ) {
        // Above the view (-1), below it (1), or neither, and how much of the line shows.
        let side = |i: &Inspection, gs: &mut GlyphSource, lay: &mut dyn FnMut(Want<'_>, &mut GlyphSource) -> LaidBlock| {
            let key = i.key_of(t, i.caret_part(t)?)?;
            let by = frame.iter().find(|f| f.0 == key)?.1;
            let (y, h) = i.caret_line(t, sheet, gs, lay)?;
            let (y, to) = (by + y, by + y + h);
            Some((i32::from(to > end && y > top) - i32::from(y < top && to < end), to.min(end) - y.max(top)))
        };
        let Some((way, _)) = side(self, gs, &mut lay).filter(|w| w.0 != 0) else {
            return;
        };
        let Some(x) = self.caret_x(t, sheet, gs, &mut lay) else {
            return;
        };
        let edge = if way < 0 { top } else { end - 1 };
        if let Some(p) = self.pos_at(t, frame, (x, edge), sheet, gs, &mut lay) {
            self.stand(t, p);
            self.goal = Some(x);
            // One that the edge cuts is not the first that shows, unless the other edge
            // cuts the next.
            if let Some((_, shows)) = side(self, gs, &mut lay).filter(|w| w.0 == way) {
                self.go_lines(t, -way, sheet, gs, &mut lay);
                if shows > 0 && side(self, gs, &mut lay).is_some_and(|w| w.0 != 0) {
                    self.stand(t, p);
                    self.goal = Some(x);
                }
            }
        }
    }

    /// One KEY event: what it asked for. The view's share of that is done;
    /// the rest is the host's. `half` is half a page in displayed lines.
    pub fn key(
        &mut self,
        t: &Transcript,
        (code, rune, mods, value): (u16, u32, u16, u32),
        half: i32,
        sheet: &Sheet,
        gs: &mut GlyphSource,
        lay: impl FnMut(Want<'_>, &mut GlyphSource) -> LaidBlock,
    ) -> Act {
        self.settle(t);
        if value != 0 {
            self.given = None;
        }
        if self.ask.is_some() {
            if let Some(c) = char::from_u32(rune).filter(|_| value != 0 && mods & MOD_ALT == 0) {
                self.type_query(t, c);
            }
            return Act::Nothing;
        }
        let act = match self.keys.feed(code, rune, mods, value) {
            // Over a program's own screen Escape gives that back, once there
            // is nothing else to let go of.
            Act::Escape if self.app && self.anchor.is_none() => Act::Insert,
            act => act,
        };
        match act {
            Act::Move(m, n) => self.go(t, m, n),
            Act::Row(n) => self.go_row(t, n),
            Act::Lines(n) => self.go_lines(t, n, sheet, gs, lay),
            Act::HalfPages(n) => self.go_lines(t, n.saturating_mul(half), sheet, gs, lay),
            Act::Select => self.toggle_select(),
            Act::Escape => self.deselect(),
            Act::Ask => self.ask = Some(Ask { text: String::new(), home: self.home(), note: None }),
            Act::Find(_) if self.query.is_empty() => self.say(Note::NoSearch),
            Act::Find(n) => {
                let pat = core::mem::take(&mut self.query);
                self.look(t, &pat, self.caret, n, None);
                self.query = pat;
            }
            Act::ReadOnly => self.say(Note::ReadOnly),
            Act::Nothing | Act::Yank | Act::Paste | Act::ClipCopy | Act::ClipPaste | Act::Insert | Act::Open => {}
        }
        act
    }

    fn home(&self) -> Home {
        Home { caret: self.caret, goal: self.goal, scroll: self.scroll, leads: self.leads, shape: self.shape }
    }

    fn go_home(&mut self, t: &Transcript, h: Home) {
        self.stand(t, h.caret);
        self.goal = h.goal;
        self.back_to = Some(h.scroll);
        self.leads = h.leads || self.shape != h.shape;
    }

    /// A character typed while a search text is asked for.
    fn type_query(&mut self, t: &Transcript, c: char) {
        let Some(mut a) = self.ask.take() else {
            return;
        };
        a.note = match c {
            // The caret goes to the first match after where the text was
            // asked for, or stays there: a preview not over yet ends so too.
            '\r' | '\n' => {
                if let Some(n) = a.note.filter(|n| *n != Note::QueryFull) {
                    self.say(n);
                }
                if !a.text.is_empty() {
                    self.query = a.text;
                }
                return;
            }
            '\x08' | '\x7f' if !a.text.is_empty() => {
                a.text.pop();
                None
            }
            '\x1b' | '\x08' | '\x7f' => {
                self.find = None;
                return self.go_home(t, a.home);
            }
            c if c.is_control() => a.note,
            c if a.text.len() + c.len_utf8() > QUERY_MAX => Some(Note::QueryFull),
            c => {
                a.text.push(c);
                None
            }
        };
        if a.note.is_none() {
            if a.text.is_empty() {
                self.find = None;
                self.go_home(t, a.home);
            } else {
                self.look(t, &a.text, a.home.caret, 1, Some(a.home));
            }
        }
        self.ask = Some(a);
    }

    /// Begin a search from `from` for the `n`th match of `pat`, before it
    /// when `n` is negative.
    fn look(&mut self, t: &Transcript, pat: &str, from: Pos, n: i32, home: Option<Home>) {
        let scan = Scan::new(&View { i: self, t }, pat, from, n < 0);
        let left = n.unsigned_abs() as usize;
        self.find = Some(Find { scan, left, passed: 0, first: None, wrapped: false, home });
    }

    /// Whether a search has more to read.
    pub fn searching(&self) -> bool {
        self.find.is_some()
    }

    /// Whether the keys after this one wait for a search to end, because they
    /// go on from there. The keys that type its text do not.
    pub fn keeps_keys_waiting(&self) -> bool {
        self.find.is_some() && self.ask.is_none()
    }

    /// Read on for a slice; whether the search ended with it.
    pub fn search(&mut self, t: &Transcript) -> bool {
        self.search_by(t, SLICE)
    }

    fn search_by(&mut self, t: &Transcript, mut left: usize) -> bool {
        let Some(mut f) = self.find.take() else {
            return false;
        };
        // One that is gone is not come round to again: the round is told by
        // the next one from here.
        if f.first.is_some_and(|p| p.0 < self.gone(t)) {
            (f.first, f.passed) = (None, 0);
        }
        loop {
            let v = View { i: self, t };
            match f.scan.run(&v, &mut left) {
                Step::More => {
                    self.find = Some(f);
                    return false;
                }
                Step::Nothing => {
                    if let Some(h) = f.home {
                        self.go_home(t, h);
                    }
                    self.say(Note::NoMatch);
                    return true;
                }
                Step::Found { at, wrapped } => {
                    f.wrapped |= wrapped;
                    f.left -= 1;
                    // Past all of them once: only the remainder is left to go.
                    if f.first == Some(at) {
                        f.left %= f.passed;
                    }
                    f.first = f.first.or(Some(at));
                    f.passed += 1;
                    if f.left > 0 {
                        f.scan.on(&v, at);
                        continue;
                    }
                    self.goal = None;
                    self.stand(t, at);
                    if f.wrapped {
                        self.say(Note::Wrapped);
                    }
                    return true;
                }
            }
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
                .find_map(|r| {
                    // Past the whole character: one that begins with an accent
                    // on it is where the caret stands already.
                    let from = if r == p.0 { textnav::group_end(&v, p).1 + 1 } else { 0 };
                    Some((r, v.runs(r, from, usize::MAX).next()?))
                })
                .unwrap_or(p),
            Motion::PrevObject => (self.gone(t)..=p.0)
                .rev()
                .find_map(|r| Some((r, v.runs(r, 0, if r == p.0 { p.1 } else { usize::MAX }).next_back()?)))
                .unwrap_or(p),
        }
    }

    /// The lines of the row at (`item`, `sub`) of `part`, and what is around one
    /// that has no height of its own.
    fn lay_row(
        &self,
        t: &Transcript,
        (part, item, sub): (Part, usize, usize),
        sheet: &Sheet,
        gs: &mut GlyphSource,
        lay: &mut impl FnMut(Want<'_>, &mut GlyphSource) -> LaidBlock,
    ) -> Option<LaidBlock> {
        let block = self.block(t, part)?;
        let row = Some(src_of(block, item, sub));
        let laid = lay(Want { part, block, view: Kept::NONE, row }, gs);
        match laid.lines.iter().find(|l| l.h == 0).map(|l| l.y) {
            Some(y) => Some(lay(Want { part, block, view: Kept::Rows(y, y + line_h(sheet)), row }, gs)),
            None => Some(laid),
        }
    }

    /// The x that the caret goes up and down by.
    fn caret_x(
        &self,
        t: &Transcript,
        sheet: &Sheet,
        gs: &mut GlyphSource,
        lay: &mut impl FnMut(Want<'_>, &mut GlyphSource) -> LaidBlock,
    ) -> Option<i32> {
        if self.goal.is_some() {
            return self.goal;
        }
        let at @ (_, item, sub) = self.place(t, self.caret.0)?;
        let laid = self.lay_row(t, at, sheet, gs, lay)?;
        let i = extent::line_of(&laid, item, sub, self.caret.1)?;
        Some(extent::col_x(&laid, i, self.caret.1, sheet, gs).0)
    }

    /// Move the caret `n` displayed lines, down when positive, keeping the x
    /// the first of a run of such motions started from.
    pub fn go_lines(
        &mut self,
        t: &Transcript,
        n: i32,
        sheet: &Sheet,
        gs: &mut GlyphSource,
        mut lay: impl FnMut(Want<'_>, &mut GlyphSource) -> LaidBlock,
    ) {
        let Some(x) = self.caret_x(t, sheet, gs, &mut lay) else {
            return;
        };
        let Some(at @ (part, item, sub)) = self.place(t, self.caret.0) else {
            return;
        };
        let Some(laid) = self.lay_row(t, at, sheet, gs, &mut lay) else {
            return;
        };
        let down = n > 0;
        // From the last line of the caret's character, whose accents may fill
        // some: the caret cannot stand on those.
        let col = if down { textnav::group_end(&View { i: self, t }, self.caret).1 } else { self.caret.1 };
        let Some(i) = extent::line_of(&laid, item, sub, col) else {
            return;
        };
        let from = ((part, (item, sub), extent::first_col(&laid, i)), extent::line_box(&laid, i, sheet).0);
        if let Some(to) = self.lines_on(t, from, n, x, sheet, gs, &mut lay) {
            self.stand(t, to);
        }
        self.goal = Some(x);
    }

    /// The place at `x` of the `n`th displayed line from one with its top at `y`
    /// in its block, or of the last there is; None if there is none.
    ///
    /// A block is laid for a stretch of its lines at a time, twice as long each
    /// time: it can be longer than there is memory for.
    #[allow(clippy::too_many_arguments)]
    fn lines_on(
        &self,
        t: &Transcript,
        (from, mut y): (Line, i32),
        n: i32,
        x: i32,
        sheet: &Sheet,
        gs: &mut GlyphSource,
        lay: &mut impl FnMut(Want<'_>, &mut GlyphSource) -> LaidBlock,
    ) -> Option<Pos> {
        let (down, mut left) = (n > 0, n.unsigned_abs());
        let mut part = from.0;
        // The line it stands on in this block; None at the edge it came in by.
        let mut on = Some(from);
        let mut to = None;
        let mut stretch = line_h(sheet).saturating_mul(32);
        while left > 0 {
            let block = self.block(t, part)?;
            let (top, end) = if down {
                (y, y.saturating_add(stretch))
            } else {
                (y.saturating_sub(stretch), y.saturating_add(1))
            };
            let row = on.map(|(_, (item, sub), _)| src_of(block, item, sub));
            let laid = lay(Want { part, block, view: Kept::Rows(top, end), row }, gs);
            let count = extent::lines(&laid);
            let its = |i: usize| (part, extent::row_on(&laid, i), extent::first_col(&laid, i));
            let at = on.and_then(|l| (0..count).find(|&i| its(i) == l));
            // Those behind it that are of the view, in the order it goes.
            let mut next = match (down, at) {
                (true, at) => at.map_or(0, |i| i + 1)..count,
                (false, at) => 0..at.unwrap_or(count),
            };
            while left > 0 {
                let Some(i) = (if down { next.next() } else { next.next_back() }) else {
                    break;
                };
                let (item, sub) = extent::row_on(&laid, i);
                let Some(r) = self.row_of(t, part, item, sub) else {
                    continue;
                };
                left -= 1;
                (on, y) = (Some(its(i)), extent::line_box(&laid, i, sheet).0);
                to = Some((r, extent::col_at(&laid, i, x)));
            }
            if left == 0 {
                break;
            }
            let whole = if down { end > laid.height } else { top <= 0 };
            if whole {
                // Into the next block.
                let Some(p) = self.beside(t, part, down) else {
                    break;
                };
                (part, on) = (p, None);
                y = if down {
                    0
                } else {
                    let block = self.block(t, part)?;
                    lay(Want { part, block, view: Kept::NONE, row: None }, gs).height
                };
            }
            stretch = stretch.saturating_mul(2);
        }
        to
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

    /// Go through the characters from `lo` to `hi`, both included, one LF
    /// between rows, for as long as `each` says; whether it did to the end.
    /// An image has none, not even an empty line.
    fn walk(&self, t: &Transcript, (lo, hi): (Pos, Pos), mut each: impl FnMut(char) -> bool) -> bool {
        let v = View { i: self, t };
        let hi = textnav::group_end(&v, hi);
        let mut first = true;
        for r in lo.0.max(self.gone(t))..=hi.0.min(self.rows.len().saturating_sub(1)) {
            if v.is_image(r) {
                continue;
            }
            if !core::mem::take(&mut first) && !each('\n') {
                return false;
            }
            let from = if r == lo.0 { lo.1 } else { 0 };
            let to = if r == hi.0 { hi.1 + 1 } else { usize::MAX };
            let text = v.text(r);
            let printed = (from..to.min(text.len())).filter_map(|c| text.at(c)).filter(|c| c.0 != REST);
            if !printed.map(|c| c.0).all(&mut each) {
                return false;
            }
        }
        true
    }

    /// What a copy takes: the selection, or the caret's row.
    fn picked(&self, t: &Transcript) -> (Pos, Pos) {
        self.selection()
            .unwrap_or(((self.caret.0, 0), (self.caret.0, View { i: self, t }.len(self.caret.0))))
    }

    pub fn text(&self, t: &Transcript, lo: Pos, hi: Pos) -> String {
        let mut out = String::new();
        self.walk(t, (lo, hi), |c| {
            out.push(c);
            true
        });
        out
    }

    /// What `y` copies.
    pub fn yank(&self, t: &Transcript) -> String {
        let (lo, hi) = self.picked(t);
        self.text(t, lo, hi)
    }

    /// The same for a clipboard that holds `max` bytes: measured first, so it
    /// is whole and takes no more memory than that, or is not made at all.
    pub fn copy(&self, t: &Transcript, max: usize) -> Result<String, Note> {
        let picked = self.picked(t);
        let mut n = 0;
        if !self.walk(t, picked, |c| {
            n += c.len_utf8();
            n <= max
        }) {
            return Err(Note::TooMuch);
        }
        if n == 0 {
            return Err(Note::NoText);
        }
        let mut out = crate::spare::vec(n).and_then(|v| String::from_utf8(v).ok()).ok_or(Note::NotCopied)?;
        self.walk(t, picked, |c| {
            out.push(c);
            true
        });
        Ok(out)
    }

    /// Whether the caret is where an object's run begins.
    pub fn on_objects_start(&self, t: &Transcript) -> bool {
        let (from, to) = self.caret_cols(t);
        View { i: self, t }.runs(self.caret.0, from, to).next().is_some()
    }

    /// The object at the caret, else the first on its row: its first and last
    /// column there, its type and its ref.
    pub fn object<'a>(&'a self, t: &'a Transcript) -> Option<(usize, usize, &'a str, &'a str)> {
        let first = || View { i: self, t }.runs(self.caret.0, 0, usize::MAX).next();
        self.object_from(t, self.on_object(t).or_else(first)?)
    }

    /// A column of the object at the caret, if it is on one.
    fn on_object(&self, t: &Transcript) -> Option<usize> {
        let (from, to) = self.caret_cols(t);
        (from..to).find(|&c| View { i: self, t }.obj((self.caret.0, c)) != 0)
    }

    /// The object that column `a` of the caret's row is of.
    fn object_from<'a>(&'a self, t: &'a Transcript, mut a: usize) -> Option<(usize, usize, &'a str, &'a str)> {
        let v = View { i: self, t };
        let row = self.caret.0;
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

    /// `object` on the screen: the part it is in, and where in that.
    pub fn object_box(
        &self,
        t: &Transcript,
        sheet: &Sheet,
        gs: &mut GlyphSource,
        mut lay: impl FnMut(Want<'_>, &mut GlyphSource) -> LaidBlock,
    ) -> Option<(Part, Placed)> {
        let (a, z, ty, refv) = self.object(t)?;
        let at @ (part, item, sub) = self.place(t, self.caret.0)?;
        let laid = self.lay_row(t, at, sheet, gs, &mut lay)?;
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

    /// The displayed line the caret is on, in its part: its top and its height.
    pub fn caret_line(
        &self,
        t: &Transcript,
        sheet: &Sheet,
        gs: &mut GlyphSource,
        mut lay: impl FnMut(Want<'_>, &mut GlyphSource) -> LaidBlock,
    ) -> Option<(i32, i32)> {
        let at @ (_, item, sub) = self.place(t, self.caret.0)?;
        let laid = self.lay_row(t, at, sheet, gs, &mut lay)?;
        Some(extent::line_box(&laid, extent::line_of(&laid, item, sub, self.caret.1)?, sheet))
    }

    /// Paint the selection, the caret and the mark under an object the caret
    /// is on over `part`, which lies at `y` of a view `h` high as `laid`.
    #[allow(clippy::too_many_arguments)]
    pub fn paint(
        &self,
        t: &Transcript,
        part: Part,
        to: &mut Canvas<'_>,
        laid: &LaidBlock,
        y: i32,
        h: i32,
        sheet: &Sheet,
        gs: &mut GlyphSource,
    ) {
        let (select, on_select) = DisplayMode::Visual.colors(&sheet.theme);
        let (block, on_block) = DisplayMode::Normal.colors(&sheet.theme);
        let caret = self.caret_cols(t);
        let here = self.caret_part(t) == Some(part);
        let object = here.then(|| self.on_object(t)).flatten().and_then(|c| self.object_from(t, c));
        for i in 0..extent::lines(laid) {
            let (ly, lh) = extent::line_box(laid, i, sheet);
            if y + ly + lh <= 0 || y + ly >= h {
                continue;
            }
            let (item, sub) = extent::row_on(laid, i);
            let Some(row) = self.row_of(t, part, item, sub) else {
                continue;
            };
            if let Some((a, b)) = self.selected(t, row) {
                if let Some(s) = extent::span_on(laid, i, a, b, sheet, gs) {
                    extent::paint_span(to, laid, y, &s, select, on_select, sheet, gs);
                }
            }
            if row != self.caret.0 {
                continue;
            }
            if let Some(s) = extent::span_on(laid, i, caret.0, caret.1, sheet, gs) {
                if self.anchor.is_some() {
                    extent::outline(to, y, &s, on_select, sheet);
                } else {
                    extent::paint_span(to, laid, y, &s, block, on_block, sheet, gs);
                }
            }
            if let Some(s) = object.and_then(|(a, z, ..)| extent::span_on(laid, i, a, z + 1, sheet, gs)) {
                to.cart.ops.push(Op::Rect {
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

/// The height of a line of body text.
fn line_h(sheet: &Sheet) -> i32 {
    ((sheet.body_px * sheet.lh_body) as i32).max(1)
}

/// A row as a layout names it, which numbers only the lines of an item that has
/// more than one.
fn src_of(b: &Block, item: usize, sub: usize) -> (usize, usize) {
    match b.items.get(item) {
        Some(Item::Table(_) | Item::Pre(_)) => (item, sub),
        _ => (item, usize::MAX),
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
    use crate::layout::{daylight_sheet, lay, layout_block, sheet_for, Edge, Lead};
    use crate::tile::bring_into_view;
    use crate::transcript::{BlockKind, Line, Style};
    use cartoon::Cartoon;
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
        let line = |l: &&str| Line::plain(l.chars().map(|ch| TCell { ch, style: 0, rest: false }).collect());
        let styles = alloc::vec![Style { fg: pal.fg, bg: pal.bg, attrs: 0, em: 0, obj: 0, hdr: 0 }];
        Block::passing(BlockKind::Foreign, lines.iter().map(line).map(Item::Line).collect(), styles, Vec::new(), false)
    }

    /// A history that goes on, and the still copy of it that is read.
    struct Host {
        live: Transcript,
        t: Transcript,
    }

    impl Host {
        fn new(live: Transcript) -> Host {
            Host { t: live.still(), live }
        }

        fn feed(&mut self, b: &[u8]) {
            self.live.feed(b);
            self.t.drop_to(self.live.blocks_dropped());
        }
    }

    /// What a host lays: of a block, what is asked for.
    fn laid(w: Want<'_>, width: i32, sheet: &Sheet, gs: &mut GlyphSource) -> LaidBlock {
        lay(w.block, width, sheet, gs, None, &Edge::default(), &Lead::default(), None, w.view, w.row).0
    }

    #[test]
    fn a_copy_is_what_y_takes_whole_or_not_at_all() {
        let t = fed(None);
        let mut i = Inspection::new(&t, tail(&["", "$ typed"]), (1, 0, 0));
        for (from, to) in [((0, 0), (11, 6)), ((8, 0), (8, 3)), ((5, 2), (7, 0)), ((5, 2), (6, 0))] {
            i.select(&t, from, to, Unit::Char);
            let all = i.yank(&t);
            let n = all.len();
            assert_eq!(i.copy(&t, n).as_deref(), Ok(all.as_str()), "{from:?}");
            assert_eq!(i.copy(&t, n - 1), Err(Note::TooMuch), "a byte short of {from:?}");
            assert_eq!(i.copy(&t, usize::MAX).unwrap().capacity(), n, "and no more memory than that");
            assert_eq!(crate::short::without_spare(|| i.copy(&t, n)), Err(Note::NotCopied));
            assert!(i.selection().is_some(), "a copy changes nothing");
        }
        // Nothing selected: the caret's row, and an empty one has nothing.
        i.click(&t, (8, 3));
        assert_eq!(i.copy(&t, 64).as_deref(), Ok(ROWS[8]));
        i.click(&t, (6, 0));
        assert_eq!((i.yank(&t).as_str(), i.copy(&t, 64)), ("", Err(Note::NoText)));
        assert_eq!(i.copy(&t, 0), Err(Note::NoText));
    }

    #[test]
    fn how_a_copy_ended_in_words() {
        use Failure::*;
        assert_eq!(Note::of_copy(Ok(7)), Note::Copied);
        for f in [Denied, Gone, Conflict, NoMemory, Busy, Unsupported, Timeout, BadHandle] {
            assert_eq!(Note::of_copy(Err(f)), Note::NotCopied, "{f:?}");
        }
        assert_eq!(Note::of_copy(Err(TooLarge)), Note::TooMuch);
        assert_eq!(Note::of_copy(Err(Invalid)), Note::NotText);
        let refusals = [Note::NotCopied, Note::TooMuch, Note::NotText, Note::NoText, Note::NoPrompt, Note::NoRun, Note::NoClipboard];
        assert!(refusals.iter().all(|n| n.words().1) && !Note::Copied.words().1);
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
        let mut h = Host::new(fed(None));
        let i = inspect(&h.t);
        let mut b = Vec::new();
        b.extend_from_slice(b"more of the same zone\n");
        wire::close(&mut b, Op::Zone);
        h.feed(&b);
        h.feed(&zone("prompt", |b| b.extend_from_slice(b"$ next\n")));
        h.feed(&zone("output", |b| b.extend_from_slice(b"new\n")));
        assert!(h.live.frozen_blocks().len() > 3, "premise: the open block froze and more came");
        let rows: Vec<String> = (0..i.row_count()).map(|r| row(&i, &h.t, r).unwrap()).collect();
        assert_eq!(rows, ROWS);
        assert_eq!(i.frozen_left(&h.t), 2);
        assert!(i.block(&h.t, Part::Frozen(1)).is_some() && i.block(&h.t, Part::Frozen(2)).is_none());
        assert_eq!(i.row_of(&h.t, Part::Frozen(2), 0, 0), None, "not taken for the open block's");
    }

    #[test]
    fn a_row_keeps_its_text_until_the_budget_takes_it() {
        for at in 0..ROWS.len() {
            let mut h = Host::new(fed(Some(3)));
            let mut i = inspect(&h.t);
            i.go_row(&h.t, at + 1);
            i.toggle_select();
            i.go(&h.t, Motion::LineEnd, 1);
            let mut said = 0;
            let mut gone = 0;
            for z in 0..6 {
                h.feed(&zone("output", |b| b.extend_from_slice(format!("later {z}\n").as_bytes())));
                for (r, text) in ROWS.iter().enumerate() {
                    if let Some(now) = row(&i, &h.t, r) {
                        assert_eq!(now, *text, "row {r} after {z}");
                        let (part, item, sub) = i.place(&h.t, r).unwrap();
                        assert_eq!(i.row_of(&h.t, part, item, sub), Some(r), "after {z}");
                    } else {
                        gone = gone.max(r + 1);
                    }
                }
                i.settle(&h.t);
                let lost = i.take_note() == Some(Note::Expired);
                if lost {
                    said += 1;
                    assert_eq!(i.caret(), (gone, 0), "the oldest row left");
                    assert_eq!(i.selection(), None);
                }
                assert!(i.caret().0 >= gone);
                i.settle(&h.t);
                assert_eq!(i.take_note(), None, "said once");
                if at >= gone {
                    assert_eq!(i.yank(&h.t), ROWS[at], "still selected, after {z}");
                }
            }
            assert_eq!(gone, 9, "premise: both frozen blocks went");
            assert_eq!(i.frozen_left(&h.t), 0);
            // Row 0 went first, and the caret that moved to row 1 lost that too.
            assert_eq!(said, match at { 0 => 2, 1..=8 => 1, _ => 0 }, "row {at}");
        }
    }

    #[test]
    fn a_selection_with_one_end_gone_is_no_selection() {
        let mut h = Host::new(fed(Some(3)));
        let mut i = inspect(&h.t);
        i.toggle_select();
        i.go(&h.t, Motion::Top, 1);
        // The anchor on a row that goes, the caret back on one that stays.
        i.deselect();
        i.toggle_select();
        i.go(&h.t, Motion::Bottom, 1);
        h.feed(&zone("output", |b| b.extend_from_slice(b"later\n")));
        h.feed(&zone("output", |b| b.extend_from_slice(b"later\n")));
        assert!(i.place(&h.t, 0).is_none(), "premise: row 0 went");
        let caret = i.caret();
        i.settle(&h.t);
        assert_eq!(i.take_note(), Some(Note::Expired));
        assert_eq!((i.selection(), i.caret()), (None, caret), "the caret had not lost its row");
    }

    #[test]
    fn a_refused_copy_brings_back_no_row_that_went() {
        // The caret on the first row and the other end past what goes, or the
        // other way round, or nothing gone.
        for (from, to, later) in [(10, 0, 2), (0, 10, 2), (10, 0, 0)] {
            for look in [false, true] {
                let mut h = Host::new(fed(Some(3)));
                let mut i = inspect(&h.t);
                i.click(&h.t, (from, 0));
                i.toggle_select();
                i.go_row(&h.t, to + 1);
                let was = i.selection();
                i.gave();
                assert_eq!((was.is_some(), i.selection()), (true, None), "premise");
                for _ in 0..later {
                    h.feed(&zone("output", |b| b.extend_from_slice(b"later\n")));
                }
                assert_eq!(i.place(&h.t, 0).is_none(), later > 0, "premise: row 0 went");
                if look {
                    i.settle(&h.t);
                }
                i.taken(false);
                i.settle(&h.t);
                assert_eq!(i.selection(), was.filter(|_| later == 0), "{from} to {to}, looked at between {look}");
            }
        }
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
        let mut h = Host::new(fed(Some(3)));
        let mut i = inspect(&h.t);
        i.go_row(&h.t, 3);
        assert_eq!(i.caret(), (2, 0));
        i.go_row(&h.t, 9999);
        assert_eq!(i.caret(), (11, 0));
        h.feed(&zone("output", |b| b.extend_from_slice(b"later\n")));
        assert!(i.place(&h.t, 0).is_none() && i.place(&h.t, 1).is_some(), "premise: row 0 went");
        i.go_row(&h.t, 2);
        assert_eq!(i.caret(), (2, 0));
        i.go_row(&h.t, 1);
        assert_eq!(i.caret(), (1, 0));
        i.go(&h.t, Motion::WordBack, 1);
        assert_eq!(i.caret(), (1, 0), "nothing before the oldest row");
        i.go(&h.t, Motion::Left, 1);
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
        // From a line's end, whatever stands left of there on the next.
        i.stand(&t, (0, 9));
        assert_eq!(i.caret(), (0, 4), "premise");
        i.go(&t, Motion::NextObject, 1);
        assert_eq!(i.caret(), (1, 0));
        i.go(&t, Motion::NextObject, 99);
        assert_eq!(i.caret(), (1, 8));
        i.go(&t, Motion::PrevObject, 99);
        assert_eq!(i.caret(), (1, 0));
    }

    #[test]
    fn an_object_that_begins_with_an_accent_is_the_carets_character() {
        let mut t = Transcript::new(libhalcyon::theme::daylight_palette());
        t.feed(&zone("output", |b| {
            obj(b, "/one", "one");
            b.extend_from_slice(b" e");
            obj(b, "/two", "\u{301}\u{302}t");
            b.extend_from_slice(b" ");
            obj(b, "/three", "three");
            b.extend_from_slice(b"\n");
        }));
        let mut i = inspect(&t);
        i.stand(&t, (0, 0));
        let mut at = Vec::new();
        for m in [Motion::NextObject, Motion::NextObject, Motion::NextObject, Motion::PrevObject, Motion::PrevObject] {
            i.go(&t, m, 1);
            at.push((i.caret(), i.object(&t).map(|o| (o.0, o.1, String::from(o.3)))));
        }
        let two = ((0, 7), Some((5, 7, String::from("/two"))));
        let three = ((0, 9), Some((9, 13, String::from("/three"))));
        assert_eq!(at, [two.clone(), three.clone(), three, two, ((0, 0), Some((0, 2, String::from("/one"))))]);
        // One that is nothing but an accent is where its letter is, and one
        // that ends in an accent begins where it does.
        let mut u = Transcript::new(libhalcyon::theme::daylight_palette());
        u.feed(&zone("output", |b| {
            b.extend_from_slice(b"x e");
            obj(b, "/accent", "\u{301}");
            b.extend_from_slice(b" ");
            obj(b, "/ends", "ab\u{301}");
            b.extend_from_slice(b" z\n");
        }));
        let mut j = inspect(&u);
        j.stand(&u, (0, 0));
        for (m, col, name) in [(Motion::NextObject, 2, "/accent"), (Motion::NextObject, 5, "/ends"), (Motion::LineEnd, 10, ""), (Motion::PrevObject, 5, "/ends"), (Motion::PrevObject, 2, "/accent")] {
            j.go(&u, m, 1);
            assert_eq!(j.caret(), (0, col), "{m:?}");
            if !name.is_empty() {
                assert_eq!(j.object(&u).map(|o| o.3), Some(name));
                assert!(j.on_objects_start(&u));
            }
        }
        // The mark is under the object the caret is on, and under none beside it.
        let sheet = &crate::layout::daylight_sheet(100);
        let mut gs = GlyphSource::new_vendored(512);
        for (col, marked) in [(0, true), (3, false), (4, true), (7, true), (8, false), (9, true)] {
            i.stand(&t, (0, col));
            assert_eq!(i.caret(), (0, col), "premise");
            let part = i.caret_part(&t).unwrap();
            let laid = layout_block(i.block(&t, part).unwrap(), 400, sheet, &mut gs);
            let mut cart = Cartoon::new();
            i.paint(&t, part, &mut Canvas::list(&mut cart), &laid, 0, 400, sheet, &mut gs);
            let marks = cart.ops.iter().filter(|o| matches!(o, cartoon::Op::Rect { h, color, .. } if *h == sheet.mark_w as u32 && *color == sheet.accent));
            assert_eq!(marks.count(), usize::from(marked), "column {col}");
        }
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
            let lay = |w: Want<'_>, gs: &mut GlyphSource| laid(w, 230, sheet, gs);
            // Every line shown, top to bottom.
            let mut lines = Vec::new();
            for part in [Part::Frozen(0), Part::Frozen(1), Part::Open, Part::Tail] {
                let laid = layout_block(i.block(&t, part).unwrap(), 230, sheet, &mut gs);
                for n in 0..extent::lines(&laid) {
                    let (item, sub) = extent::row_on(&laid, n);
                    lines.extend(i.row_of(&t, part, item, sub).map(|r| (part, n, r)));
                }
            }
            assert!(lines.len() > ROWS.len() + 2, "premise: something wrapped");
            let shown = |i: &Inspection, gs: &mut GlyphSource| {
                let (part, item, sub) = i.place(&t, i.caret().0).unwrap();
                let laid = layout_block(i.block(&t, part).unwrap(), 230, sheet, gs);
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

    /// The caret stands on whole characters, and one with accents enough
    /// fills lines of its own.
    #[test]
    fn a_character_that_fills_lines_is_passed_like_one() {
        let mut t = Transcript::new(libhalcyon::theme::daylight_palette());
        t.feed(&zone("output", |b| {
            b.extend_from_slice(b"top\nab");
            b.extend_from_slice("\u{301}".repeat(400).as_bytes());
            b.extend_from_slice(b"cd\nend\n");
        }));
        let mut gs = GlyphSource::new_vendored(512);
        for sheet in sheets().iter() {
            let i = &mut inspect(&t);
            let lay = |w: Want<'_>, gs: &mut GlyphSource| laid(w, 230, sheet, gs);
            let laid = layout_block(i.block(&t, Part::Frozen(0)).unwrap(), 230, sheet, &mut gs);
            assert!(laid.lines.len() > 6, "premise: the accents wrap");
            let last = i.row_count() - 1;
            for from in [(0, 0), (0, 2), (1, 0), (1, 1)] {
                i.goal = None;
                i.stand(&t, from);
                for _ in 0..8 {
                    let was = i.caret();
                    i.go_lines(&t, 1, sheet, &mut gs, lay);
                    assert!(i.caret() > was || was.0 == last, "down from {was:?}");
                }
                assert_eq!(i.caret().0, last, "from {from:?}");
                for _ in 0..8 {
                    let was = i.caret();
                    i.go_lines(&t, -1, sheet, &mut gs, lay);
                    assert!(i.caret() < was || was.0 == 0, "up from {was:?}");
                }
                assert_eq!(i.caret().0, 0, "from {from:?}");
            }
        }
    }

    /// The boxes filled in `color` when every part is painted, one under the
    /// other from `y`, in a view `h` high.
    fn painted(i: &Inspection, t: &Transcript, w: i32, (mut y, h): (i32, i32), sheet: &Sheet, gs: &mut GlyphSource, color: u32) -> Vec<(i32, i32, i32, i32)> {
        let mut cart = Cartoon::new();
        for part in (0..i.frozen_left(t)).map(Part::Frozen).chain([Part::Open, Part::Tail]) {
            let laid = layout_block(i.block(t, part).unwrap(), w, sheet, gs);
            i.paint(t, part, &mut Canvas::list(&mut cart), &laid, y, h, sheet, gs);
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
                let rows = (0..extent::lines(&laid)).map(|n| extent::row_on(&laid, n));
                lines += rows.filter(|&(item, sub)| i.row_of(&t, part, item, sub).is_some()).count();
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

    /// A history of `n` numbered rows in one block, and a still copy's view of it.
    fn numbered(n: usize) -> (Transcript, Inspection) {
        let mut t = Transcript::with_caps(libhalcyon::theme::daylight_palette(), 64, 1 << 24, 1 << 20);
        t.feed(&zone("output", |b| (0..n).for_each(|k| b.extend_from_slice(format!("row {k}\n").as_bytes()))));
        let i = Inspection::new(&t, tail(&["$"]), (0, 0, 1));
        (t, i)
    }

    /// The caret is brought anywhere in a long block, and none of the layouts
    /// made for that keeps more lines than are passed over in its last stretch.
    #[test]
    fn a_long_way_is_gone_in_stretches() {
        let (t, mut i) = numbered(4000);
        let mut gs = GlyphSource::new_vendored(512);
        let sheet = &sheets()[1];
        i.go_row(&t, 1);
        for (n, most) in [(10, 90), (-3, 90), (3, 90), (2000, 1600), (-1990, 1600), (3900, 2700)] {
            let was = i.caret().0;
            let kept = core::cell::Cell::new(0);
            i.go_lines(&t, n, sheet, &mut gs, |w, gs| {
                let l = laid(w, 400, sheet, gs);
                kept.set(kept.get().max(l.lines.len()));
                l
            });
            assert_eq!(i.caret().0 as i32, was as i32 + n, "{n} from {was}");
            assert!((1..=most).contains(&kept.get()), "{n} from {was}: {} lines at once", kept.get());
        }
    }

    /// Where a view of `h` shows a point is the nearest line of the block, near
    /// or far, and only a stretch of it is laid to know.
    #[test]
    fn a_point_is_on_the_line_that_is_nearest() {
        let (t, i) = numbered(3000);
        let mut gs = GlyphSource::new_vendored(512);
        let sheet = &sheets()[0];
        let whole = layout_block(i.block(&t, Part::Frozen(0)).unwrap(), 400, sheet, &mut gs);
        let key = i.key_of(&t, Part::Frozen(0)).unwrap();
        let frame = [(key, -500, whole.height)];
        for (y, far) in [(-500, false), (0, false), (77, false), (whole.height / 2, false), (whole.height + 900, true), (-2000, true)] {
            let kept = core::cell::Cell::new(0);
            let p = i.pos_at(&t, &frame, (0, y), sheet, &mut gs, |w, gs| {
                let l = laid(w, 400, sheet, gs);
                kept.set(kept.get().max(l.lines.len()));
                l
            });
            let away = |l: &crate::layout::LaidLine| (l.y - 500 - y).max(y - (l.y - 500 + l.h - 1)).max(0);
            let near = whole.lines.iter().min_by_key(|l| away(l)).unwrap();
            assert_eq!(p, Some((near.src_item, 0)), "at {y}");
            assert!(kept.get() < if far { 400 } else { 20 }, "at {y}: {} lines", kept.get());
        }
    }

    /// The wheel turns: the caret stays on its line while that shows, and is
    /// then the first or the last whole line that does; what is selected goes on
    /// to it. A key takes the view back to where the caret is.
    #[test]
    fn a_caret_comes_along_with_a_view_that_was_moved() {
        let (t, mut i) = numbered(200);
        let mut gs = GlyphSource::new_vendored(512);
        let sheet = &sheets()[1];
        let whole = layout_block(i.block(&t, Part::Frozen(0)).unwrap(), 400, sheet, &mut gs);
        let key = i.key_of(&t, Part::Frozen(0)).unwrap();
        let tail_h = layout_block(i.tail(), 400, sheet, &mut gs).height;
        let h = 150;
        assert!(i.follows(), "one who begins to read does so where the view is");
        i.click(&t, (100, 4));
        let shape = (400, 150, whole.height + tail_h);
        assert!(i.leads(shape), "a caret that was moved");
        i.toggle_select();
        let line = |r: usize| (whole.lines[r].y, whole.lines[r].h);
        let mut were = (0, 0);
        for top in (line(100).0 - h - 400..line(100).0 + 400).step_by(7) {
            let frame = [(key, -top, whole.height), (OPEN_KEY, whole.height - top, 0), (TAIL_KEY, whole.height - top, tail_h)];
            let was = i.caret().0;
            i.view_moved();
            i.come_along(&t, &frame, (0, h), sheet, &mut gs, |w, gs| laid(w, 400, sheet, gs));
            i.shown(whole.height + tail_h - h - top, shape);
            let shows = |r: usize| line(r).0 >= top && line(r).0 + line(r).1 <= top + h;
            let r = i.caret().0;
            assert!(shows(r), "row {r} in the view from {top}");
            assert_eq!(i.caret().1, 4, "at the x it had");
            if shows(was) {
                assert_eq!(r, was, "it stays while it shows");
                were.0 += 1;
            } else {
                assert!(!shows(r.wrapping_sub(1)) || !shows(r + 1), "at an edge");
                were.1 += 1;
            }
            assert_eq!(i.selection(), Some(((100, 4).min(i.caret()), (100, 4).max(i.caret()))));
            assert!(!i.leads(shape) && !i.follows(), "the view stays where it was taken, and the caret there");
        }
        assert!(were.0 > 10 && were.1 > 10, "premise: {were:?}");
        i.go(&t, Motion::Left, 1);
        assert!(i.leads(shape));
    }

    /// A line as high as the view or higher fills it, and no more is asked of the
    /// view that shows it.
    #[test]
    fn a_view_follows_a_line_no_further_than_it_must() {
        // 1000 of content, 100 of it seen; `up` counts from the bottom.
        let f = |up, y, h| bring_into_view(up, 1000 - y - h, h, 100);
        assert_eq!(f(0, 900, 20), 0, "the top line of the view");
        assert_eq!(f(0, 980, 20), 0, "the bottom one");
        assert_eq!(f(0, 899, 20), 1, "one above it");
        assert_eq!(f(300, 700, 20), 280, "below");
        assert_eq!(f(300, 100, 20), 800, "far above: the line at the top");
        assert_eq!(f(0, 500, 150), 350, "one that is higher shows its end");
        assert_eq!((f(350, 500, 150), f(380, 500, 150)), (350, 380), "and any part of it is it");
        assert_eq!(f(900, 500, 150), 400, "or its beginning");
    }

    #[test]
    fn a_sideways_motion_forgets_the_kept_x() {
        let t = fed(None);
        let mut gs = GlyphSource::new_vendored(256);
        let sheet = &sheets()[0];
        let lay = |w: Want<'_>, gs: &mut GlyphSource| laid(w, 600, sheet, gs);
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
        i.go_lines(&t, 2, sheet, &mut gs, |w, gs| laid(w, 300, sheet, gs));
        i.toggle_select();
        i.settle(&t);
        assert_eq!((i.caret(), i.yank(&t).as_str(), i.take_note()), ((0, 0), "", None));
        assert_eq!(i.object(&t), None);
        assert_eq!(i.selected(&t, 0), Some((0, 1)));
    }

    /// Type `keys` as a host gives them, `n` characters to a slice: a key that
    /// waits for a search gets one that has ended, one that does not gets
    /// `head` slices of its preview.
    fn type_in(i: &mut Inspection, t: &Transcript, keys: &str, n: usize, head: usize) -> Act {
        let sheet = &sheets()[0];
        let mut gs = GlyphSource::new_vendored(64);
        let mut act = Act::Nothing;
        for c in keys.chars() {
            while i.keeps_keys_waiting() {
                i.search_by(t, n);
            }
            act = i.key(t, (0, c as u32, crate::input::held(c), 1), 5, sheet, &mut gs, |w, gs| laid(w, 400, sheet, gs));
            for _ in 0..head {
                i.search_by(t, n);
            }
        }
        act
    }

    /// Where `text` is, by looking at every place.
    fn matches(i: &Inspection, t: &Transcript, text: &str) -> Vec<Pos> {
        let text: Vec<char> = text.chars().collect();
        let mut out = Vec::new();
        for r in 0..i.row_count() {
            let row: Vec<char> = row(i, t, r).unwrap_or_default().chars().collect();
            out.extend((0..row.len()).filter(|&c| row[c..].starts_with(&text)).map(|c| (r, c)));
        }
        out
    }

    #[test]
    fn a_search_leads_where_its_text_says_however_it_was_typed() {
        let t = fed(None);
        for from in [(0, 0), (1, 8), (4, 9), (8, 3), (11, 7)] {
            for text in ["a", "n", "ndb", "version  42", "e {", "e\u{301}s", "\u{e9}", "typed", "zz", "l", "$ "] {
                let mut fresh = inspect(&t);
                fresh.stand(&t, from);
                let all = matches(&fresh, &t, text);
                let end = textnav::group_end(&View { i: &fresh, t: &t }, from);
                let (want, note) = match (all.iter().find(|&&p| p > end), all.first()) {
                    (Some(&p), _) => (p, None),
                    (None, Some(&p)) => (p, Some(Note::Wrapped)),
                    _ => (from, Some(Note::NoMatch)),
                };
                for typed in [format!("/{text}"), format!("/{text}q\x7f"), format!("/n\x08{text}")] {
                    for (n, head) in [(1, 0), (3, 2), (SLICE, 1), (1, 500)] {
                        let mut i = inspect(&t);
                        i.stand(&t, from);
                        type_in(&mut i, &t, &typed, n, head);
                        assert_eq!(i.mode(), DisplayMode::Command);
                        assert!(!i.keeps_keys_waiting(), "typing never waits");
                        // Accepted before its preview is over, or after.
                        type_in(&mut i, &t, "\r", n, 0);
                        assert_eq!((i.mode(), i.asking()), (DisplayMode::Normal, None));
                        while i.searching() {
                            assert!(i.keeps_keys_waiting());
                            i.search_by(&t, n);
                        }
                        assert_eq!((i.caret(), i.take_note()), (want, note), "{typed:?} from {from:?} by {n}, {head}");
                        assert_eq!(i.query, text);
                    }
                }
            }
        }
    }

    #[test]
    fn a_search_text_is_shown_with_what_it_leads_to() {
        let t = fed(None);
        let mut i = inspect(&t);
        i.stand(&t, (4, 0));
        let mut told = |keys: &str| {
            type_in(&mut i, &t, keys, SLICE, 1);
            (i.asking().map(|(s, n)| (String::from(s), n)), i.caret(), i.take_note())
        };
        let shown = |s: &str, n| Some((String::from(s), n));
        assert_eq!(told("/"), (shown("", None), (4, 0), None));
        assert_eq!(told("n"), (shown("n", None), (4, 6), None));
        assert_eq!(told("d"), (shown("nd", Some(Note::Wrapped)), (1, 8), None));
        assert_eq!(told("x"), (shown("ndx", Some(Note::NoMatch)), (4, 0), None), "back where it was asked for");
        assert_eq!(told("\x01"), (shown("ndx", Some(Note::NoMatch)), (4, 0), None), "no character");
        assert_eq!(told("\x7f\x7f"), (shown("n", None), (4, 6), None));
        assert_eq!(told("\x7f"), (shown("", None), (4, 0), None));
        assert_eq!(told("\x7f"), (None, (4, 0), None), "nothing left to take back");
        // A key given up with leaves nothing for `n`.
        assert_eq!(told("n"), (None, (4, 0), Some(Note::NoSearch)));
        assert_eq!(told("/ndb\r"), (None, (1, 8), Some(Note::Wrapped)));
        // An empty text leaves the last as it was, and so does one given up.
        assert_eq!(told("/\r/zz\x1b0n"), (None, (1, 8), None));
    }

    #[test]
    fn escape_gives_back_all_a_search_moved() {
        let t = fed(None);
        let mut gs = GlyphSource::new_vendored(64);
        let sheet = &sheets()[0];
        for head in [0, 1] {
            let mut i = inspect(&t);
            // A selection, an x kept by a vertical motion, a scrolled view.
            type_in(&mut i, &t, "ggjjvl$j", SLICE, 1);
            let (was, x) = (i.selection(), i.goal);
            assert!(was.is_some() && x.is_some(), "premise");
            i.shown(77, (400, 300, 900));
            type_in(&mut i, &t, "/typed", SLICE, head);
            assert_eq!(i.caret() == (11, 2), head == 1, "premise: a preview, or none yet");
            i.shown(0, (400, 300, 900));
            let mut up = 0;
            i.show(&t, &mut up);
            assert_eq!(up, 0, "nothing given back yet");
            type_in(&mut i, &t, "\x1b", SLICE, 0);
            assert!(!i.searching());
            assert_eq!((i.selection(), i.goal, i.mode()), (was, x, DisplayMode::Visual));
            i.show(&t, &mut up);
            assert_eq!(up, 77);
            up = 5;
            i.show(&t, &mut up);
            assert_eq!(up, 5, "once");
            // Escape has done nothing else: the next one ends the selection.
            i.key(&t, (0, 0x1b, 0, 1), 5, sheet, &mut gs, |w, gs| laid(w, 400, sheet, gs));
            assert_eq!(i.selection(), None);
        }
    }

    #[test]
    fn a_search_text_takes_presses_and_repeats_up_to_its_limit() {
        let t = fed(None);
        let mut gs = GlyphSource::new_vendored(64);
        let sheet = &sheets()[0];
        let mut i = inspect(&t);
        type_in(&mut i, &t, "/", SLICE, 1);
        let mut key = |i: &mut Inspection, c: char, mods: u16, value: u32| {
            i.key(&t, (0, c as u32, mods, value), 5, sheet, &mut gs, |w, gs| laid(w, 400, sheet, gs));
            String::from(i.asking().expect("still asked for").0)
        };
        assert_eq!(key(&mut i, 'a', 0, 1), "a");
        assert_eq!(key(&mut i, 'a', 0, 2), "aa");
        assert_eq!(key(&mut i, 'a', 0, 0), "aa", "a release");
        assert_eq!(key(&mut i, 'a', MOD_ALT, 1), "aa", "Alt");
        assert_eq!(key(&mut i, '\0', 0, 1), "aa", "a key without a rune");
        while i.asking().unwrap().0.len() + 3 <= QUERY_MAX {
            key(&mut i, '\u{20ac}', 0, 1);
        }
        assert_eq!((i.asking().unwrap().0.len(), i.asking().unwrap().1), (4094, None), "premise");
        let full = key(&mut i, '\u{20ac}', 0, 1);
        assert_eq!(i.asking(), Some((full.as_str(), Some(Note::QueryFull))));
        assert_eq!(full.len(), 4094, "refused, not cut");
        assert_eq!(key(&mut i, '\u{e9}', 0, 1).len(), QUERY_MAX);
        assert_eq!(i.asking().unwrap().1, None);
        key(&mut i, 'z', 0, 1);
        assert_eq!(i.asking().unwrap().1, Some(Note::QueryFull));
        type_in(&mut i, &t, "\r", SLICE, 0);
        assert_eq!((i.take_note(), i.query.len()), (None, QUERY_MAX), "what was refused is over");
    }

    #[test]
    fn n_goes_round_all_matches_and_a_count_as_if_typed_so_often() {
        let t = fed(None);
        for text in ["n", "ndb", "e"] {
            let mut i = inspect(&t);
            i.stand(&t, (0, 0));
            type_in(&mut i, &t, &format!("/{text}\r"), 2, 0);
            let all = matches(&i, &t, text);
            for k in 0..3 * all.len() {
                while i.searching() {
                    i.search_by(&t, 2);
                }
                assert_eq!(i.caret(), all[k % all.len()]);
                assert_eq!(i.take_note(), (k > 0 && k % all.len() == 0).then_some(Note::Wrapped), "{text} {k}");
                type_in(&mut i, &t, "n", 2, 0);
            }
            for (key, step) in [('n', 1i64), ('N', -1)] {
                for count in [1, 2, 3, 5, 8, 13, 99_999] {
                    let mut i = inspect(&t);
                    i.stand(&t, all[0]);
                    i.query = String::from(text);
                    type_in(&mut i, &t, &format!("{count}{key}"), 2, 0);
                    let mut slices = 0;
                    while i.searching() {
                        i.search_by(&t, 100);
                        slices += 1;
                    }
                    let want = (step * count).rem_euclid(all.len() as i64) as usize;
                    assert_eq!(i.caret(), all[want], "{count}{key} of {text}");
                    let wraps = if step > 0 { count >= all.len() as i64 } else { true };
                    assert_eq!(i.take_note(), wraps.then_some(Note::Wrapped));
                    assert!(slices < 9, "{slices}: round no more than it has to");
                }
            }
        }
    }

    #[test]
    fn a_search_extends_a_selection() {
        let t = fed(None);
        let mut i = inspect(&t);
        type_in(&mut i, &t, "gg0v$jk", SLICE, 1);
        assert!(i.goal.is_some(), "premise");
        type_in(&mut i, &t, "/ndb\r", SLICE, 1);
        assert_eq!((i.selection(), i.goal), (Some(((0, 0), (1, 8))), None), "and leaves the x it was kept at");
        type_in(&mut i, &t, "n", SLICE, 1);
        assert_eq!(i.selection(), Some(((0, 0), (1, 8))));
    }

    #[test]
    fn what_expires_during_a_search_is_not_found_and_not_gone_back_to() {
        for text in ["aurora", "zz"] {
            let mut h = Host::new(fed(Some(3)));
            let mut i = inspect(&h.t);
            i.stand(&h.t, (0, 0));
            type_in(&mut i, &h.t, &format!("/{text}"), 4, 0);
            for _ in 0..8 {
                h.feed(&zone("output", |b| b.extend_from_slice(b"later\n")));
            }
            assert!(i.place(&h.t, 8).is_none(), "premise: every frozen row went");
            type_in(&mut i, &h.t, "\r", 4, 0);
            while i.searching() {
                i.search_by(&h.t, 4);
            }
            assert_eq!((i.caret(), i.take_note()), ((9, 0), Some(Note::Expired)), "the loss outlasts {text}");
        }
    }

    #[test]
    fn a_count_goes_round_what_is_left_when_its_first_match_goes() {
        for count in 99_990..99_996 {
            let pal = libhalcyon::theme::daylight_palette();
            let mut t = Transcript::with_caps(pal, 8, 1 << 20, 10_000);
            for _ in 0..8 {
                t.feed(&zone("output", |b| b.extend_from_slice(b"ax\n")));
            }
            let mut h = Host::new(t);
            let mut i = inspect(&h.t);
            i.stand(&h.t, (0, 1));
            i.query = String::from("x");
            let all = matches(&i, &h.t, "x");
            type_in(&mut i, &h.t, &format!("{count}n"), 1, 0);
            while i.find.as_ref().unwrap().first.is_none() {
                i.search_by(&h.t, 1);
            }
            let left = i.find.as_ref().unwrap().left;
            assert_eq!((i.find.as_ref().unwrap().first, left), (Some(all[1]), count - 1), "premise");
            for _ in 0..3 {
                h.feed(&zone("output", |b| b.extend_from_slice(b"later\n")));
            }
            assert!(i.place(&h.t, 1).is_none() && i.place(&h.t, 3).is_some(), "premise: some went, some are left");
            let mut slices = 0;
            while i.searching() {
                i.search_by(&h.t, 100);
                slices += 1;
                assert!(slices < 9, "round no more than it has to");
            }
            let kept: Vec<Pos> = all.iter().copied().filter(|p| i.place(&h.t, p.0).is_some()).collect();
            assert_eq!(i.caret(), kept[(left - 1) % kept.len()], "{count}n");
        }
    }

    #[test]
    fn a_key_that_edits_is_told_so() {
        let t = fed(None);
        let mut i = inspect(&t);
        let was = i.caret();
        assert_eq!(type_in(&mut i, &t, "x", SLICE, 0), Act::ReadOnly);
        assert_eq!((i.caret(), i.take_note()), (was, Some(Note::ReadOnly)));
    }

    #[test]
    fn the_copies_are_counted_and_follow_a_theme() {
        let t = fed(None);
        let bare = Inspection::new(&t, tail(&[]), (0, 0, 0)).cost(&t);
        let more = Inspection::new(&t, tail(&["0123456789".repeat(40).as_str()]), (0, 0, 0)).cost(&t);
        assert!(more >= bare + 400 * core::mem::size_of::<TCell>(), "{bare} {more}");
        let mut i = inspect(&t);
        let old = libhalcyon::theme::daylight_palette();
        let mut new = old;
        new.fg = 0xff01_0203;
        i.remap_palette(old, new);
        assert!(i.tail().styles.iter().all(|s| s.fg != old.fg));
    }
}

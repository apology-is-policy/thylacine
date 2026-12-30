// A tile's model -- the live grid + the scrollback transcript (HALCYON 14.11.1).
//
// One `Tile` per leaf terminal. It holds two structures, not one (14.11.1):
//
//   - the live grid   -- the current screen, what CellDiff mutates.
//   - the scrollback  -- the existing block/zone `Transcript`, now fed by
//                        ScrollOff (lines that left the top of the grid) and
//                        Beacon frames, not by a raw VT byte stream. It is pure
//                        history: everything that has scrolled off.
//
// They are separate because the grid spans zone boundaries (14.11.1): the last
// `rows` lines routinely straddle a prompt, so the grid cannot be "one zone's
// block". The grid is zone-agnostic; the transcript carries the zone structure.
//
// `apply` is the record -> model dispatch (14.11.2). Record order is load-bearing
// and guaranteed by the producer (the rows that left, then one CellDiff, before every
// Control/Mode), so a zone frame lands at the exact point between the
// cells it separates. The frames of a line (a table's row or cell, an object, an
// emphasis) come before the cells around them: each cell names its own. This module runs NO VT parser and cuts NO zones itself:
// the kaua-term pre-digested the VT, and the Beacon cut rides the SAME
// `Transcript::feed` the console path uses (14.11.4), so the format-fuzz surface
// (parsing an untrusted per-tile stream) is one parser, audited once.

use alloc::boxed::Box;
use alloc::collections::{BTreeSet, VecDeque};
use alloc::string::String;
use alloc::vec::Vec;

use crate::grid::Grid;
use crate::layout::{
    blank_line, caret_in_block, lay, lay_again, paint_block, Edge, LaidBlock, LaidLine, Lead, Piece, Sheet, View,
};
use crate::inks::Inks;
use crate::inlinecache::InlineCache;
use crate::input::{inspects, Act, HeldKey};
use crate::inspect::{Inspection, Note, Part, Rows, Shape, Unit, Want};
use crate::menu::{object_under, Placed};
use crate::mouse::{Mouse, Reads, Release, Shown};
use crate::raster::{GlyphSource, FACE_BODY, FACE_MONO};
use crate::transcript::{
    Block, Item, LineAt, SpanMap, SpanTag, Transcript, DEFAULT_MAX_BLOCKS, DEFAULT_MAX_COST,
    DEFAULT_MAX_LINES_PER_BLOCK,
};
use cartoon::{Canvas, Cartoon, Op};
use kaua_term::{Control, Record, ScreenMode};
use libhalcyon::interaction_wire::MAX_TEXT;
use textnav::Pos;
use vt::{Palette, ATTR_ITALIC, ATTR_REVERSE, ATTR_UNDERLINE};

/// PL-4b-ii: a render's cached proportional live tail -- the laid live block,
/// the per-grid-row provenance `(item, row within the item, start column)`
/// (the row is `usize::MAX` for a plain line; a rebuilt table's rows and a
/// pre's lines share one item and differ by row), and the tail's screen-y --
/// that a click inverts through (`Tile::live_laid`).
type LiveLaid = (LaidBlock, Vec<(usize, usize, usize)>, i32);

/// x, y, w, h.
type Rect = (i32, i32, i32, i32);

/// What a key that copies or pastes leaves to the session.
#[derive(PartialEq, Eq, Debug)]
pub enum Clip {
    /// This text to its clipboard.
    Copy(Vec<u8>),
    /// Back to the prompt, with ut's paste key.
    Paste,
}

/// A reader in the transcript (docs/HALCYON-INTERACTION-TRANSCRIPT.md): the
/// tile as it stood when that began, which is shown in its place, and where in
/// it they are.
pub struct Reader {
    i: Inspection,
    still: Tile,
    /// What this takes as it begins.
    holds: usize,
}

impl Reader {
    /// `f`, with the tile's pictures: the still copy has none of its own.
    fn lent<R>(&mut self, media: &mut InlineCache, f: impl FnOnce(&mut Inspection, &mut Tile) -> R) -> R {
        core::mem::swap(&mut self.still.media, media);
        let r = f(&mut self.i, &mut self.still);
        core::mem::swap(&mut self.still.media, media);
        r
    }
}

impl Reads for Box<Reader> {
    fn pos_at(&mut self, s: &mut Shown<'_>, at: (i32, i32), gs: &mut GlyphSource) -> Option<Pos> {
        let (frame, sheet) = (&*s.frame, s.sheet);
        self.lent(s.media, |i, t| i.pos_at(&t.scrollback, frame, at, sheet, gs, |w, gs| t.lay_want(w, t.painted.width, sheet, gs)))
    }

    fn go_on(&mut self, s: &mut Shown<'_>, n: i32, x: i32, gs: &mut GlyphSource) -> Pos {
        let sheet = s.sheet;
        self.lent(s.media, |i, t| i.go_on(&t.scrollback, n, x, sheet, gs, |w, gs| t.lay_want(w, t.painted.width, sheet, gs)))
    }

    fn select(&mut self, from: Pos, to: Pos, unit: Unit) {
        self.i.select(&self.still.scrollback, from, to, unit);
    }

    fn click(&mut self, at: Pos) {
        self.i.click(&self.still.scrollback, at);
    }
}

/// What a view that is scrolled up is held by: the first line of text in it,
/// by the column its laid piece begins at, or the first picture; how far under
/// that piece's top the view's top edge lay (below 0: it began lower); and the
/// offset it was painted with. `y` is where its block was painted, or for a row
/// of the live grid the tail, also once that row has left it; `tall` the height
/// of a picture, 0 for a line.
#[derive(Clone, Copy)]
struct Held {
    at: Place,
    col: usize,
    below: i32,
    y: i32,
    tall: i32,
    scroll_up: i32,
}

impl Held {
    /// How far under the top of its piece, `h` high now, the view's edge
    /// belongs. In a picture the edge stays at the same place of the picture,
    /// whatever size it has. A line laid less high than it was still begins
    /// above the edge, or ends at it.
    fn edge(&self, h: i32) -> i32 {
        match self.tall {
            tall if tall > 0 && self.below > 0 => (self.below as i64 * h as i64 / tall as i64) as i32,
            _ => self.below.min(h),
        }
    }
}

/// Whose text each cell of the grid that was painted is, by the cells' serials:
/// what a program writes over it before the click is not what was clicked.
#[derive(Default)]
struct PaintedGrid {
    cols: usize,
    spans: Vec<u32>,
}

/// What a render was laid with. Records land between a render and the click
/// that is made on its picture.
#[derive(Clone, Copy)]
struct Painted {
    width: i32,
    /// The same for a reader, with the view's height.
    shape: Shape,
    /// How far the view was from its end.
    up: i32,
    /// The id of the block that was open.
    open: u64,
}

/// So wide that every row is one line: a key can come before the first render.
const NEVER_LAID: i32 = 1 << 20;

impl Default for Painted {
    fn default() -> Painted {
        Painted { width: NEVER_LAID, shape: (0, 0, 0), up: 0, open: 0 }
    }
}

#[derive(Clone, Copy)]
enum Place {
    /// A line of the history.
    Line(LineAt),
    /// The line of a row of the live grid: the row's number among all that
    /// leave the grid, and the cut it was counted in (`Transcript::rewraps`).
    Row { nth: u64, cut: u64 },
    /// A line of a still screen, which has no grid: its item and its row there.
    Tail { item: usize, row: usize },
}

/// The laid piece of a source line that column `col` is in, or the picture it is
/// shown as: (y, height). A row that was asked for is always one or the other.
fn piece_at(laid: &LaidBlock, item: usize, row: usize, col: usize) -> Option<(i32, i32)> {
    let mut own = laid.lines.iter().filter(|l| l.src_item == item && l.src_row == row);
    let first = own.next();
    let line = own.filter(|l| first_col(l) <= col).last().or(first).map(|l| (l.y, l.h));
    line.or_else(|| laid.pictures.iter().find(|p| p.item == item).map(|p| (p.y, p.h)))
}

fn first_col(l: &LaidLine) -> usize {
    l.segs.first().map_or(0, |s| s.src_col as usize)
}

/// The first line or picture of `laid`, painted from `y`, that shows below
/// `top`: the one that the layout told, or if that ends above, the first of
/// those it kept. The exit badge is no line of the text.
fn first_piece(laid: &LaidBlock, y: i32, top: i32) -> Option<Piece> {
    let shows = |p: &Piece| p.item != usize::MAX && y + p.y + p.h > top;
    let line = |l: &LaidLine| Piece { item: l.src_item, row: l.src_row, col: first_col(l), y: l.y, h: l.h, picture: None };
    laid.first.filter(shows).or_else(|| {
        let line = laid.lines.iter().map(line).find(shows);
        let picture = laid.pictures.iter().copied().find(shows);
        line.into_iter().chain(picture).min_by_key(|p| p.y)
    })
}

/// The history and the live tail as one flow, laid for a view.
struct Flow {
    width: i32,
    live: LaidBlock,
    /// The live tail's block, and whether a picture among its cells asks for them
    /// again.
    live_b: Option<Block>,
    cut: bool,
    /// A grid row -> (logical line, row in it, start column).
    prov: Vec<(usize, usize, usize)>,
    /// Where the history ends, and how far behind that the tail begins.
    total: i32,
    tail_gap: i32,
    height: i32,
}

/// One block's place in the tile's flow.
#[derive(Clone)]
struct Stand {
    id: u64,
    rev: u32,
    /// How many items it had.
    items: u32,
    /// The badge that stands under it. Not while rows of its zone are still on
    /// the screen: the live tail has the badge then.
    badge: Option<i64>,
    from: Edge,
    lead: Lead,
    /// Whether it has empty rows only.
    empty: bool,
    /// The blocks that `lead` was read of: the first behind it that shows
    /// anything, and the first that says something; None for the live tail.
    next: [Option<(u64, u32)>; 2],
    height: i32,
    to: Edge,
    /// A picture that it has the caption of has come or gone since.
    stale: bool,
}

pub struct Tile {
    pub grid: Grid,
    /// The palette that the terminal's host writes in, while it is behind.
    inks: Inks,
    pub media: crate::inlinecache::InlineCache,
    pub scrollback: Transcript,
    /// What history and images may take together, and what the images took when both
    /// were told to stop growing.
    allowance: usize,
    stopped: Option<usize>,
    pub mode: ScreenMode,
    /// OSC 0/2 title (the child's own; "" until it sets one).
    pub title: String,
    /// HALCYON-INSTRUMENT 14.6: what became of the tile's process. `Live`
    /// paints as always; a retained tile paints no caret and, under the
    /// Instrument profile, its state's body mark -- the `Process ended`
    /// line, the `Connection lost` strip. Set by the session (the bin
    /// judges the stream); the legacy profile's frozen affordance is
    /// unchanged by it.
    pub fate: crate::chrome::Fate,
    /// HALCYON-INSTRUMENT section 10: the caret's blink step, as the LAST
    /// paint used it. `steps(2, start)` is two-valued, so this is the whole
    /// of the caret's animation state -- there is no per-caret origin,
    /// because a CSS animation with no restart trigger is free-running and
    /// the phase comes off the monotonic clock alone.
    ///
    /// TRUE is the resting value, and deliberately so: under section 9.5's
    /// reduced motion the caret is STATIC, which means painted, not absent.
    /// A tile nobody drives a clock into therefore paints exactly as it did
    /// before this field existed. Written by the session through
    /// [`Tile::set_caret_on`]; the console renderer paints no caret at all.
    pub caret_on: bool,
    exit: Option<i32>,
    /// A pending bell affordance the render consumes once (no kernel bell).
    bell: bool,
    /// HALCYON 14.13: a clear (ED 2 / ED 3 / RIS) erased the normal screen
    /// and nothing has scrolled off since. With history, the render lays the
    /// tail under its own top padding with the history ending at the view's
    /// top edge and a full view below it. The normal screen's, so an
    /// alt-screen excursion leaves it as it was.
    pinned: bool,
    /// Rows have arrived since the producer last painted the screen.
    rows_came: bool,
    /// Rows have left a cleared page and its repaint is on its way: another row is under the
    /// pointer by then. A press waits for it, no longer than a paint for a program's frame.
    pub page: vt::FrameHold,
    /// The frame being painted shows the grid whole (`paint_frame`).
    whole: bool,
    /// The producer acknowledged a resize: the CellDiff after the ack is its
    /// repaint of the whole grid at the dims it applied.
    resize_acked: bool,
    /// The screen mode flipped and the producer's repaint of the screen it
    /// flipped to has not landed: the grid still shows the other one.
    screen_pending: bool,
    /// Where every block of the scrollback stands, the open one last, laid at
    /// `heights_width` (block ids are strictly increasing along it). A block's
    /// layout depends on its content, the width, the pictures in it, what the
    /// block before it left (`from`) and what comes behind it (`lead`), so a few bytes per block are
    /// enough to position every block without laying it out -- a render then
    /// lays out ONLY the blocks that intersect the view. The old whole-history
    /// layout was a transient of ~1.8x the retained bytes, outside every
    /// budget: one tile with ~20K rows of history ended the whole session at
    /// its next paint. `Block::rev` counts what a block still takes after its
    /// freeze: its zone's rows as they leave the screen, a late exit mark.
    heights: VecDeque<Stand>,
    /// The heights of all that has gone from its front.
    shed: i32,
    /// What a view that is scrolled up showed first when it was last painted.
    held: Option<Held>,
    heights_width: i32,
    /// H-4d: the last render's block placement -- (block id, or u64::MAX for
    /// the open block; screen y; height) for EVERY block, in transcript
    /// order -- the hit map for a click on an obj run and the anchor for the
    /// keyboard menu (the console's `frame`).
    pub frame: Vec<(u64, i32, i32)>,
    /// H-4d: serial -> span state, noted after every Beacon frame fed; the
    /// grid's cells and the scrolled-off rows resolve their spans through it.
    pub spans: SpanMap,
    /// Blocks laid out by the last `render`, one that it laid twice counted twice, and by the `follow`s
    /// behind it (the window's witness).
    pub laid_last: usize,
    /// Visual lines that the last `render` kept (the transient's witness:
    /// bounded by the view and the live screen, never the history).
    pub laid_lines_last: usize,
    /// Items of the history that the last `render` laid, kept or not: its work.
    pub laid_items_last: usize,
    /// Rows that the last `sync_heights` looked at to see what goes on behind a
    /// block.
    pub walked_last: usize,
    /// PL-4b-ii: the last proportional render's live tail -- (the laid live
    /// block, the per-grid-row provenance, the tail's screen-y) -- so a click
    /// on the tail (`grid_click` / `grid_run_rect`) inverts through the SAME
    /// geometry the render painted, not the mono cell grid. None before the
    /// first render, and while the grid holds an app's frame (the alt screen,
    /// and its last frame until the normal screen's repaint lands): the tail
    /// is the mono `paint_grid` then, with nothing to click. Rebuilt every render
    /// (O(grid), never the history), so
    /// a stale cache never outlives one frame; a click uses the last frame's
    /// layout exactly as the block `frame` does.
    live_laid: Option<LiveLaid>,
    /// What the last render was laid with, for the same inverse.
    painted: Painted,
    painted_grid: PaintedGrid,
    /// 7.7: whether the last render reserved the indicator's lane (the
    /// content overflowed the view). The layout width follows it, and a
    /// flip re-lays once in the frame that sees it.
    lane: bool,
    /// The lane passes the last render took (bounded at three; r2 B-F1).
    lane_passes: u8,
    /// Who reads in the transcript, if anyone does: then that is what is shown.
    reader: Option<Box<Reader>>,
    /// What the last one searched for.
    query: String,
    mouse: Mouse<Box<Reader>>,
    /// The key that went to the transcript when it was pressed.
    key_here: HeldKey,
    /// The surface's size, for the mouse.
    size: (i32, i32),
    /// HALCYON 14.3: the program's synchronized frame (DEC mode 2026) and
    /// the bound on how long it may hold this tile's paint. The records
    /// open and close it; the session asks it before painting.
    pub hold: vt::FrameHold,
}

impl Tile {
    /// HALCYON-INSTRUMENT 9.4 (I-7): re-theme this tile in place on a live
    /// theme change -- the live grid and the retained scrollback both remap
    /// their cell colours from `old` to `new` (`vt::remap_color`). The
    /// session ALSO tells the tile's pts host (`Input::Palette`), whose own
    /// re-emit will overwrite the live grid; this remap closes the window
    /// until that arrives, and what the host writes in the old palette until
    /// then is put into the new one as it lands (`inks`). A repaint is the
    /// caller's (`dirty`).
    pub fn set_palette(&mut self, old: Palette, new: Palette) {
        self.let_go();
        self.inks.turn(new);
        self.grid.remap_palette(old, new);
        self.keep_up();
        match self.reader.as_mut() {
            Some(r) => {
                self.scrollback.remap_palette_with(&mut r.still.scrollback, old, new);
                r.i.remap_palette(old, new);
            }
            None => self.scrollback.remap_palette(old, new),
        }
    }

    pub fn new(cols: usize, rows: usize, pal: Palette) -> Tile {
        Tile::with_budget(cols, rows, pal, DEFAULT_MAX_COST)
    }

    /// A tile whose scrollback holds at most `max_cost` bytes -- a session's
    /// tiles share ONE budget (their sum, not each, must fit the heap).
    pub fn with_budget(cols: usize, rows: usize, pal: Palette, max_cost: usize) -> Tile {
        Tile {
            grid: Grid::new(cols, rows, pal.fg, pal.bg),
            scrollback: {
                // A tile's transcript is FRAME-fed (the text is grid cells):
                // structure is rebuilt from the tagged cells.
                let mut t = Transcript::with_caps(
                    pal,
                    DEFAULT_MAX_BLOCKS,
                    max_cost / 2,
                    DEFAULT_MAX_LINES_PER_BLOCK,
                );
                t.set_cells_mode(true);
                t
            },
            inks: Inks::new(pal),
            media: crate::inlinecache::InlineCache::new(max_cost / 2),
            allowance: max_cost,
            stopped: None,
            mode: ScreenMode::Normal,
            title: String::new(),
            fate: crate::chrome::Fate::Live,
            caret_on: true,
            exit: None,
            bell: false,
            pinned: false,
            rows_came: false,
            page: vt::FrameHold::default(),
            whole: false,
            resize_acked: false,
            screen_pending: false,
            heights: VecDeque::new(),
            shed: 0,
            held: None,
            heights_width: 0,
            frame: Vec::new(),
            spans: SpanMap::new(),
            laid_last: 0,
            laid_lines_last: 0,
            laid_items_last: 0,
            walked_last: 0,
            live_laid: None,
            painted: Painted::default(),
            painted_grid: PaintedGrid::default(),
            lane: false,
            lane_passes: 0,
            reader: None,
            query: String::new(),
            mouse: Mouse::default(),
            key_here: HeldKey::default(),
            size: (0, 0),
            hold: vt::FrameHold::default(),
        }
    }

    /// H-4d: the block under screen `y` in the last render, with its y:
    /// the click hit map. None on the grid tail or the gaps.
    pub fn hit(&self, y: i32) -> Option<(u64, i32)> {
        self.frame
            .iter()
            .find(|f| y >= f.1 && y < f.1 + f.2)
            .map(|f| (f.0, f.1))
    }

    /// Where the block that the last render placed under `key` is now: its
    /// index in the history, usize::MAX for the open block.
    pub fn block_painted(&self, key: u64) -> Option<usize> {
        let id = if key == u64::MAX { self.painted.open } else { key };
        if id == self.scrollback.open_block().id {
            return Some(usize::MAX);
        }
        self.scrollback.frozen_blocks().iter().position(|b| b.id == id)
    }

    /// The object at a point of the last picture, and where its run is on it.
    pub fn object_at(&mut self, x: i32, y: i32, sheet: &Sheet, gs: &mut GlyphSource) -> Option<Placed> {
        if self.reader.is_some() {
            return self.in_reader(|i, t| t.object_in(i, (x, y), sheet, gs))?;
        }
        let (key, by) = self.hit(y)?;
        let ((rx, ry, rw, rh), ty, refv) = if key == GRID_KEY {
            let (at, (ty, refv)) = self.grid_click(x, y - by)?;
            (at, ty.into(), refv.into())
        } else {
            let index = self.block_painted(key)?;
            object_under(self.block_at(index)?, (x, y - by), |view, row| {
                self.lay_painted(index, sheet, gs, view, row).unwrap_or_default()
            })?
        };
        Some(((rx, by + ry, rw, rh), ty, refv))
    }

    /// The same of a still copy, in the reader's view `i` of it.
    fn object_in(&self, i: &Inspection, (x, y): (i32, i32), sheet: &Sheet, gs: &mut GlyphSource) -> Option<Placed> {
        let (key, by) = self.hit(y)?;
        let part = i.part_of(&self.scrollback, key)?;
        let block = i.block(&self.scrollback, part)?;
        let ((rx, ry, rw, rh), ty, refv) = object_under(block, (x, y - by), |view, row| {
            self.lay_want(Want { part, block, view, row }, self.painted.width, sheet, gs)
        })?;
        Some(((rx, by + ry, rw, rh), ty, refv))
    }

    /// The object at the reader's caret, or the first on its row, as the last
    /// render laid it.
    pub fn object_at_caret(&mut self, sheet: &Sheet, gs: &mut GlyphSource) -> Option<Placed> {
        self.in_reader(|i, t| {
            let sb = &t.scrollback;
            let (part, ((x, y, w, h), ty, refv)) =
                i.object_box(sb, sheet, gs, |w, gs| t.lay_want(w, t.painted.width, sheet, gs))?;
            let key = i.key_of(sb, part)?;
            let by = t.frame.iter().find(|f| f.0 == key)?.1;
            Some(((x.min(t.painted.width), by + y, w, h), ty, refv))
        })?
    }

    /// What is read, or would be once the button that is down drags.
    fn view_mut(&mut self) -> Option<&mut Reader> {
        match self.reader.as_deref_mut() {
            Some(r) => Some(r),
            None => self.mouse.unseen_mut().map(|r| &mut **r),
        }
    }

    pub fn insp(&self) -> Option<&Inspection> {
        self.reader.as_ref().map(|r| &r.i)
    }

    /// The reader's view, and the still transcript that it is of.
    pub fn reads(&self) -> Option<(&Inspection, &Transcript)> {
        self.reader.as_ref().map(|r| (&r.i, &r.still.scrollback))
    }

    pub fn insp_mut(&mut self) -> Option<&mut Inspection> {
        self.reader.as_mut().map(|r| &mut r.i)
    }

    /// `f` of the reader's view and the still copy that is of, if there is one.
    fn in_reader<R>(&mut self, f: impl FnOnce(&mut Inspection, &mut Tile) -> R) -> Option<R> {
        Some(self.reader.as_mut()?.lent(&mut self.media, f))
    }

    /// This tile as it stands, for a reader. It has no grid: its screen is the tail
    /// that the reader has, where `prov` says the grid's rows are.
    fn still(&self, prov: &[(usize, usize, usize)]) -> Tile {
        let mut t = Tile::with_budget(1, 1, self.scrollback.palette(), 0);
        t.scrollback = self.scrollback.still();
        t.fate = self.fate.clone();
        // A page that rows have left flows again: those are over the tail here.
        t.pinned = self.pinned && !self.rows_came;
        (t.lane, t.painted) = (self.lane, self.painted);
        t.frame = self.frame.clone();
        (t.heights, t.heights_width) = (self.heights.clone(), self.heights_width);
        t.held = self.held.and_then(|was| {
            let at = match was.at {
                Place::Row { nth, cut } => {
                    let (item, row) = self.row_in(prov, nth, cut)?;
                    Place::Tail { item, row }
                }
                at => at,
            };
            Some(Held { at, ..was })
        });
        t
    }

    /// What a reader takes of the heap to begin with, where the last frame has `spots`, and
    /// as much again for what their first keys ask of it; and what the history copies when
    /// all it has takes a mark.
    fn reader_cost(&self, spots: usize) -> usize {
        let rows = self.grid.dims().1;
        let screen = self.scrollback.live_bytes(self.grid.cells()) + rows * core::mem::size_of::<Item>();
        let places = self.heights.len() * core::mem::size_of::<Stand>() + spots * core::mem::size_of::<(u64, i32, i32)>();
        2 * (core::mem::size_of::<Reader>() + Inspection::cost_of(&self.scrollback, rows) + screen + places)
            + self.scrollback.marks_bytes()
    }

    /// The view as it is, with a caret in it where the program's is. None when
    /// there is no memory for that but what a frame needs (`ballast`).
    fn freeze(&self, spots: usize) -> Option<Box<Reader>> {
        let (rows, _room) = Rows::for_reader(&self.scrollback, self.grid.dims().1, self.reader_cost(spots))?;
        Some(self.copied(rows))
    }

    fn copied(&self, rows: Rows) -> Box<Reader> {
        let app = !self.holds_normal_frame();
        let (tail, prov) = if app { self.app_tail() } else { self.live_block() };
        let mut still = self.still(&prov);
        if app {
            still.held = None;
        }
        let (row, col, _) = self.grid.cursor();
        // None while its row has left.
        let row = if app { Some(row) } else { row.checked_sub(self.over()) };
        let at = match row.and_then(|r| prov.get(r)) {
            Some(&(item, usize::MAX, start)) => (item, 0, start + col),
            Some(&(item, sub, start)) => (item, sub, start + col),
            None => (usize::MAX, 0, 0),
        };
        let mut i = Inspection::with(rows, &still.scrollback, tail, at);
        i.query = self.query.clone();
        i.app = app;
        i.begins(if app { 0 } else { self.painted.up });
        let holds = i.cost(&still.scrollback) + still.heights.len() * core::mem::size_of::<Stand>();
        Box::new(Reader { i, still, holds })
    }

    fn begin(&mut self, r: Box<Reader>) {
        // The tail that a click would look into is not shown any more.
        self.live_laid = None;
        self.reader = Some(r);
        self.reckon();
    }

    /// Move through a frozen view from here on. Output goes on into the
    /// transcript. False when there is no memory for the view.
    pub fn inspect(&mut self) -> bool {
        let Some(r) = self.freeze(self.frame.len()) else {
            return false;
        };
        self.let_go();
        self.begin(r);
        true
    }

    /// Back to the live screen.
    pub fn leave_inspection(&mut self) {
        if let Some(r) = self.reader.take() {
            self.query = r.i.query;
        }
        self.let_go();
    }

    /// What the history has dropped goes from the view too, also from one that a press has
    /// frozen and nobody has seen.
    fn keep_up(&mut self) {
        let dropped = self.scrollback.blocks_dropped();
        let gone = (self.fate == crate::chrome::Fate::Disconnected).then(|| self.fate.clone());
        if let Some(r) = self.view_mut() {
            if let Some(fate) = gone {
                r.still.fate = fate;
            }
            r.still.scrollback.drop_to(dropped);
        }
    }

    /// Count what a view holds beside the history against the same budget: what it begins
    /// with only if it is shown, for a click costs no history. What changes under it the
    /// history counts itself.
    fn reckon(&mut self) {
        match &self.reader {
            Some(r) => self.scrollback.set_held_beside(r.holds),
            None if self.mouse.unseen().is_none() => self.scrollback.nobody_reads(),
            None => {}
        }
        self.keep_up();
    }

    /// The mouse, over what the last frame showed, for as long as `f` takes;
    /// `h` is the surface's height, `up` how far the view is from its end. A drag may have
    /// begun an inspection, and shows what the press was made on, there too.
    fn with_mouse<R>(
        &mut self,
        h: i32,
        up: &mut i32,
        sheet: &Sheet,
        gs: &mut GlyphSource,
        f: impl FnOnce(&Tile, &mut Mouse<Box<Reader>>, &mut Option<Box<Reader>>, &mut Shown<'_>, &mut GlyphSource) -> R,
    ) -> R {
        self.keep_up();
        let mut mouse = core::mem::take(&mut self.mouse);
        let mut reader = self.reader.take();
        let mut media = core::mem::replace(&mut self.media, InlineCache::new(0));
        let was = reader.is_some();
        let mut frame = core::mem::take(reader.as_mut().map_or(&mut self.frame, |r| &mut r.still.frame));
        let r = f(self, &mut mouse, &mut reader, &mut Shown { frame: &mut frame, h, sheet, media: &mut media }, gs);
        (self.mouse, self.media) = (mouse, media);
        match reader {
            Some(mut r) => {
                r.still.frame = frame;
                if was {
                    self.reader = Some(r);
                } else {
                    *up = r.i.up();
                    self.begin(r);
                }
            }
            None => {
                self.frame = frame;
                self.reckon();
            }
        }
        r
    }

    /// The pointer is at a point of the surface.
    pub fn pointer(&mut self, at: (i32, i32)) {
        self.mouse.moved(at);
    }

    pub fn pointer_at(&self) -> Option<(i32, i32)> {
        self.mouse.at()
    }

    /// A press in progress is over, whatever its button does: the pointer or
    /// what it was on has gone.
    pub fn let_go(&mut self) {
        self.mouse.let_go();
        self.reckon();
    }

    /// The last click opened a menu.
    pub fn opened_a_menu(&mut self) {
        self.mouse.opened_a_menu();
    }

    /// The surface has this size now.
    pub fn surface(&mut self, size: (i32, i32)) {
        if core::mem::replace(&mut self.size, size) != size {
            self.let_go();
        }
    }

    /// The left button went down there at `now`.
    pub fn press(&mut self, now: u64, h: i32, up: &mut i32, sheet: &Sheet, gs: &mut GlyphSource) {
        let object = self.mouse.at().and_then(|(x, y)| self.object_at(x, y, sheet, gs));
        // The view of a press whose release was lost.
        self.let_go();
        self.with_mouse(h, up, sheet, gs, |t, m, reader, s, gs| {
            let spots = s.frame.len();
            m.press(now, object, reader, || t.freeze(spots), s, gs)
        })
    }

    /// Take a drag to where the pointer is, or on past the view's edge.
    /// Whether that shows.
    pub fn drag(&mut self, now: u64, h: i32, up: &mut i32, sheet: &Sheet, gs: &mut GlyphSource) -> bool {
        self.with_mouse(h, up, sheet, gs, |_, m, reader, s, gs| m.drag(now, reader, s, gs))
    }

    /// When a drag held at the view's edge goes on.
    pub fn drag_due(&self) -> Option<u64> {
        self.mouse.due()
    }

    /// The left button came up.
    pub fn release(&mut self, now: u64, h: i32, up: &mut i32, sheet: &Sheet, gs: &mut GlyphSource) -> Release {
        self.with_mouse(h, up, sheet, gs, |_, m, reader, s, gs| m.release(now, reader, s, gs))
    }

    /// A key of the inspected transcript: what it asked for. The view's share
    /// of that is done; the rest is the caller's. `half` is half a page in
    /// lines.
    pub fn inspect_key(
        &mut self,
        key: (u16, u32, u16, u32),
        half: i32,
        sheet: &Sheet,
        gs: &mut GlyphSource,
    ) -> Act {
        self.keep_up();
        self.in_reader(|i, t| {
            i.key(&t.scrollback, key, half, sheet, gs, |w, gs| t.lay_want(w, t.painted.width, sheet, gs))
        })
        .unwrap_or(Act::Nothing)
    }

    /// The keys that copy and paste, with Space before them or without: what
    /// the session is to do for one, or the bar says why there is nothing.
    /// `clipboard`: the session has one.
    /// `alive`: its program runs.
    pub fn clip(&mut self, act: Act, clipboard: bool, alive: bool) -> Option<Clip> {
        let at_prompt = alive && self.at_prompt();
        let Reader { i, still, .. } = &mut **self.reader.as_mut()?;
        let why = match act {
            _ if !clipboard => Note::NoClipboard,
            Act::Yank => Note::SpaceY,
            Act::Paste => Note::SpaceP,
            Act::ClipCopy => match i.copy(&still.scrollback, MAX_TEXT) {
                Ok(text) => {
                    i.gave();
                    return Some(Clip::Copy(text.into_bytes()));
                }
                Err(why) => why,
            },
            _ if at_prompt => return Some(Clip::Paste),
            _ => Note::NoPrompt,
        };
        i.say(why);
        None
    }

    /// Whether what is typed for the reader reaches a prompt: no full-screen
    /// program has the screen, and no command runs.
    pub fn at_prompt(&self) -> bool {
        self.normal_screen_shown() && !self.running()
    }

    /// Go on with the inspection's search for a slice; whether it ended.
    pub fn search(&mut self) -> bool {
        self.keep_up();
        self.reader.as_mut().is_some_and(|r| r.i.search(&r.still.scrollback))
    }

    /// The wheel moves the view of a reader: the caret goes with it, not it with
    /// the caret.
    pub fn view_moved(&mut self) {
        if let Some(i) = self.insp_mut() {
            i.view_moved();
        }
    }

    /// The screen of a full-screen program as `live_block` has a normal one: a
    /// line for each of its rows, whatever it meant by them.
    fn app_tail(&self) -> (Block, Vec<(usize, usize, usize)>) {
        let (cols, rows) = (self.grid.dims().0, self.grid.content_rows());
        let (mut b, prov) =
            self.scrollback.live_block(self.grid.cells(), cols, rows, &alloc::vec![false; rows], &SpanMap::new(), false);
        // No zone of the shell's has a row there, nor a badge.
        (b.badges, b.first_zone) = (Vec::new(), None);
        (b, prov)
    }

    /// The block at `index`, laid as the last render laid it: of it what `view`
    /// says, and the source row `row` (`layout::lay`). None when a picture in it has
    /// come or gone since.
    pub fn lay_painted(&self, index: usize, sheet: &Sheet, gs: &mut GlyphSource, view: View,
        row: Option<(usize, usize)>) -> Option<LaidBlock> {
        let b = self.block_at(index)?;
        let at = self.heights.iter().find(|s| s.id == b.id && !s.stale)?;
        Some(self.lay_at(b, at, self.painted.width, sheet, gs, view, row))
    }

    /// The block at `index` of the history, usize::MAX for the open one.
    fn block_at(&self, index: usize) -> Option<&Block> {
        match index {
            usize::MAX => Some(self.scrollback.open_block()),
            _ => self.scrollback.frozen_blocks().get(index),
        }
    }

    #[allow(clippy::too_many_arguments)]
    fn lay_at(&self, b: &Block, at: &Stand, width: i32, sheet: &Sheet, gs: &mut GlyphSource, view: View,
        row: Option<(usize, usize)>) -> LaidBlock {
        let was = Some((at.items as usize, &at.to));
        lay_again(b, width, sheet, gs, Some(&self.media), &at.from, &at.lead, at.badge, was, view, row).0
    }

    /// The live screen's block, behind the history.
    fn lay_tail(&self, b: &Block, width: i32, sheet: &Sheet, gs: &mut GlyphSource, view: View,
        row: Option<(usize, usize)>) -> LaidBlock {
        let top = Edge::default();
        let from = self.heights.back().filter(|_| !self.pinned).map_or(&top, |at| &at.to);
        lay(b, width, sheet, gs, Some(&self.media), from, &Lead::default(), None, view, row).0
    }

    /// What a reader's view asks of its still copy.
    fn lay_want(&self, w: Want<'_>, width: i32, sheet: &Sheet, gs: &mut GlyphSource) -> LaidBlock {
        let Want { part, block, view, row } = w;
        if part == Part::Tail {
            return self.lay_tail(block, width, sheet, gs, view, row);
        }
        match self.heights.iter().find(|at| at.id == block.id) {
            Some(at) => self.lay_at(block, at, width, sheet, gs, view, row),
            // Its place is to be found anew: as if it stood alone.
            None => lay(block, width, sheet, gs, Some(&self.media), &Edge::default(), &Lead::default(), None, view, row).0,
        }
    }

    /// Every block with its place and its key in `frame`, in their order.
    fn stands(&self) -> impl Iterator<Item = (u64, &Block, &Stand)> {
        let open = self.scrollback.open_block();
        self.scrollback
            .frozen_blocks()
            .iter()
            .map(|b| (b.id, b))
            .chain(core::iter::once((u64::MAX, open)))
            .zip(self.heights.iter())
            .map(|((key, b), at)| (key, b, at))
    }

    /// The first block of the history that is `it`, with its key and its top in the flow.
    fn block_where(&self, sheet: &Sheet, it: impl Fn(u64, &Block) -> bool) -> Option<(i32, u64, &Block, &Stand)> {
        let mut rel = sheet.pad_top;
        for (key, b, at) in self.stands() {
            if it(key, b) {
                return Some((rel, key, b, at));
            }
            rel += at.height;
        }
        None
    }

    /// The grid's rows that the history has already. The screen begins behind
    /// them, and its rows are counted from there wherever one is named: by a
    /// mark, by `prov`.
    fn over(&self) -> usize {
        if self.whole {
            return 0;
        }
        self.scrollback.rows_here().min(self.grid.dims().1)
    }

    /// How many rows of the screen are in the picture: those with text, and what
    /// is over its cursor. An empty one if all that it had have left.
    fn shown_rows(&self) -> usize {
        self.grid.content_rows().saturating_sub(self.over()).max(1)
    }

    /// The screen as the block that the tail is laid from.
    fn live_block(&self) -> (Block, Vec<(usize, usize, usize)>) {
        let (over, cols) = (self.over(), self.grid.dims().0);
        self.scrollback.live_block(
            &self.grid.cells()[over * cols..],
            cols,
            self.shown_rows(),
            &self.grid.wrapped()[over..],
            &self.spans,
            self.grid.top_continues() || !self.whole && self.scrollback.reaches_screen(),
        )
    }

    /// The span a cell of the painted grid was written under (None: no obj).
    fn painted_tag(&self, r: usize, c: usize) -> Option<SpanTag> {
        let p = &self.painted_grid;
        let serial = *p.spans.get(r * p.cols..)?.get(..p.cols)?.get(c)?;
        self.spans.get(serial).filter(|t| t.obj != 0)
    }

    fn note_painted_grid(&mut self) {
        let (over, cols) = (self.over(), self.grid.dims().0);
        let p = &mut self.painted_grid;
        p.cols = cols;
        p.spans.clear();
        p.spans.extend(self.grid.cells()[over * cols..].iter().map(|c| c.span));
    }

    /// The obj run under a tail-relative point of the picture: its rect there,
    /// and what it presents. The tail is proportional (PL-4b), so the click
    /// inverts through the last render's cached layout -- `x`/`y` relative to
    /// the tail's top-left (the caller subtracts the tail's screen-y): the laid
    /// line under `y`, its logical column under `x`, then the `prov` inverse
    /// back to the grid's (row, col). None in an app's frame: a command chosen
    /// for what is there would be typed into the app.
    pub fn grid_click(&self, x: i32, y: i32) -> Option<(Rect, (&str, &str))> {
        if x < 0 || y < 0 {
            return None;
        }
        let (live_lb, prov, _) = self.live_laid.as_ref()?;
        let line = live_lb.lines.iter().find(|l| y >= l.y && y < l.y + l.h)?;
        let (r, c) = prov_inverse(prov, line.src_item, line.src_row, col_at_x(line, x)?, self.painted_grid.cols)?;
        let t = self.painted_tag(r, c)?;
        let its = |c: &usize| self.painted_tag(r, *c) == Some(t);
        let start = (0..=c).rev().take_while(its).last()?;
        let rect = self.painted_rect(r, start, (start..).take_while(its).count())?;
        Some((rect, self.scrollback.obj_in_block(t.block, t.obj)?))
    }

    /// Where the `n` cells from `c0` on of row `r` of the painted grid are in the
    /// tail. A run that is wrapped has its FIRST laid piece: the menu opens at the
    /// pointer, and this only tells what it is for.
    fn painted_rect(&self, r: usize, c0: usize, n: usize) -> Option<Rect> {
        let (live_lb, prov, _) = self.live_laid.as_ref()?;
        let &(item, row, start) = prov.get(r)?;
        let (a, b) = (start + c0, start + c0 + n);
        for line in live_lb.lines.iter() {
            if line.src_item != item || line.src_row != row {
                continue;
            }
            let shown = line.cols();
            let (aa, bb) = (a.max(shown.start), b.min(shown.end));
            if aa >= bb {
                continue;
            }
            let x0 = crate::extent::text_x(line, aa, 0).0;
            let x1 = crate::extent::text_x(line, bb - 1, 0).1;
            return Some((x0, line.y, (x1 - x0).max(1), line.h));
        }
        None
    }

    /// Text and raster retention split one per-pane allowance; a quota change
    /// invalidates all height entries whose inline references may have expired.
    pub fn set_content_budget(&mut self, bytes: usize) {
        self.allowance = bytes;
        self.share_out();
    }

    /// While there is no memory to grow by, history and images take no more than
    /// they do now: the oldest goes as new comes, and nothing goes before that.
    pub fn stop_growing(&mut self, stop: bool) {
        if stop == self.stopped.is_some() {
            return;
        }
        self.stopped = stop.then(|| self.media.bytes());
        self.scrollback.stand_still(stop);
        self.share_out();
    }

    fn share_out(&mut self) {
        let half = self.allowance / 2;
        self.scrollback.set_max_cost(half);
        let gone = self.media.set_limit(half.min(self.stopped.unwrap_or(half)));
        self.pictures_changed(&gone);
    }

    /// Every block is laid anew for its height, those of a view too.
    fn lay_anew(&mut self) {
        self.heights.clear();
        if let Some(r) = self.view_mut() {
            r.still.heights.clear();
        }
    }

    /// The pictures `ids` have come or gone: the blocks with their captions are laid anew for the
    /// height, those of a view too. The rest of the history is not, or a program that shows one
    /// picture after another would have every frame lay all of it.
    fn pictures_changed(&mut self, ids: &[u128]) {
        if ids.is_empty() {
            return;
        }
        self.mark_stale(ids);
        if let Some(r) = self.view_mut() {
            r.still.mark_stale(ids);
        }
    }

    fn mark_stale(&mut self, ids: &[u128]) {
        let one = |id: Option<u128>| id.is_some_and(|id| ids.contains(&id));
        // Text that only names a picture is no caption. Few blocks name one: the rest is not read.
        let shows = |b: &&Block| {
            b.objs.iter().any(|o| one(crate::inlinecache::image_id(&o.ty, &o.refv)))
                && b.items.iter().any(|item| one(crate::inlinecache::captioned(b, item)))
        };
        let blocks = self.scrollback.frozen_blocks().iter().chain([self.scrollback.open_block()]);
        let of: Vec<u64> = blocks.filter(shows).map(|b| b.id).collect();
        for at in self.heights.iter_mut().filter(|at| of.contains(&at.id)) {
            at.stale = true;
        }
    }

    /// TC-1b (HALCYON 14.13): the user's Super+K -- forget this tile's
    /// history and nothing else. What the span ring names survives as husks
    /// -- a superset of what the live cells resolve, as it must be: a diff in
    /// flight and a hidden main screen carry older serials -- and an inline
    /// image stays while an object that survived names it. The pin goes with
    /// the history it pinned against, and the last frame's placements with
    /// the blocks they placed.
    pub fn forget_history(&mut self) {
        // It deletes what is being read.
        self.leave_inspection();
        let named = self.spans.named();
        // An image no object names yet is still to be captioned (`view`
        // uploads first): it is not history, so it stays.
        let captioned: BTreeSet<u128> = self
            .scrollback
            .objs()
            .filter_map(|(ty, refv)| crate::inlinecache::image_id(ty, refv))
            .collect();
        // Of a hidden main screen the grid says nothing, nor of one whose rows
        // have all left.
        let first = match self.mode {
            ScreenMode::Normal => self.live_block().0.first_zone,
            ScreenMode::AltScreen => None,
        };
        self.scrollback.forget(&named);
        self.scrollback.forget_badges(first);
        let keep: BTreeSet<u128> = self
            .scrollback
            .objs()
            .filter_map(|(ty, refv)| crate::inlinecache::image_id(ty, refv))
            .collect();
        self.media
            .retain(|id| keep.contains(&id) || !captioned.contains(&id));
        self.pinned = false;
        self.heights.clear();
        self.frame.clear();
        // The open block keeps its id and counts its items from 0 again.
        if let Some(Held { at: at @ Place::Line(_), .. }) = self.held.as_mut() {
            *at = Place::Line(LineAt::GONE);
        }
    }

    pub fn place_image(&mut self, id: u128, w: u32, h: u32, argb: Vec<u32>) -> bool {
        let Some(changed) = self.media.insert(id, w, h, argb) else { return false };
        self.pictures_changed(&changed);
        self.scrollback.seq = self.scrollback.seq.wrapping_add(1);
        true
    }

    /// The record -> model dispatch (14.11.2).
    pub fn apply(&mut self, rec: Record) {
        self.land(rec);
        self.keep_up();
    }

    fn land(&mut self, rec: Record) {
        match rec {
            Record::CellDiff {
                mut changed,
                cursor,
                wrapped,
                top_continues,
            } => {
                if self.inks.see(changed.iter().map(|(_, _, c)| c)) {
                    self.inks.bring(changed.iter_mut().map(|(_, _, c)| c));
                }
                self.note_written(changed.iter().map(|(_, _, c)| c));
                self.grid.apply_celldiff(&changed, cursor, &wrapped, top_continues);
                self.screen_pending = false;
                // The producer's reply to a resize -- the ack, then every
                // cell of its grid -- at the dims the grid has now: the grid
                // is the producer's cut again. A reply to an earlier resize
                // (other dims) settles nothing, and one at another width
                // re-cut the producer's lines where the grid does not show
                // it: the ack names no resize, so a reply at these dims may
                // have come before it, from a resize the grid went back to.
                // Either screen: the producer re-cuts its main screen
                // beneath the alt screen too.
                let reply = core::mem::take(&mut self.resize_acked);
                let (cols, rows) = self.grid.dims();
                if reply && wrapped.len() == rows && changed.len() == cols * rows {
                    self.scrollback.settle_grid_shed();
                } else if reply && changed.len() != cols * wrapped.len() {
                    self.scrollback.note_grid_recut();
                }
                // The scrolled-off fragment the transcript holds continues
                // into row 0 only while the producer says so; the moment it
                // does not (row 0 restarted as a line of its own), the
                // fragment is complete as it stands and lands as a line --
                // never glued to whatever row scrolls off next. The alt
                // screen reports false throughout (it has no history) but
                // the main screen returns intact at alt-leave, so a fragment
                // rides out a TUI session and rejoins its row then.
                if !top_continues && self.mode == ScreenMode::Normal {
                    self.scrollback.flush_scroll_pending(&self.spans);
                }
                // The rows that scrolled off before this repaint are gone
                // from the grid only now.
                self.scrollback.note_grid_moved();
                // Output has filled the screen: the view flows again.
                if core::mem::take(&mut self.rows_came) {
                    self.pinned = false;
                    self.page = vt::FrameHold::default();
                }
                self.held_row_landed();
            }
            Record::ScrollOff { mut rows, wrapped } => {
                self.rows_came = true;
                if self.pinned {
                    self.page.open();
                }
                // Rows are as wide as the producer's screen. At another width than
                // the grid's a resize is on its way that the producer has not read,
                // or whose reply was taken for a later one's: what they count is no
                // rows of this grid.
                let cols = self.grid.dims().0;
                if rows.iter().any(|r| r.len() != cols) {
                    self.scrollback.note_grid_recut();
                }
                if self.inks.see(rows.iter().flatten()) {
                    self.inks.bring(rows.iter_mut().flatten());
                }
                self.note_written(rows.iter().flatten());
                self.scrollback
                    .push_scrolled_rows(&rows, &wrapped, &self.spans);
                self.held_row_landed();
            }
            Record::Control(c) => self.apply_control(c),
            // The producer's top flag on the next normal-screen CellDiff says
            // whether a held soft-wrapped fragment still has its continuation
            // (PL-3); the mode flip itself decides nothing.
            Record::Mode(m) => {
                self.screen_pending |= m != self.mode;
                self.mode = m;
            }
        }
    }

    /// A cell written after the open `rule` frame (its serial at or past the
    /// rule's) is the line the rule precedes: the episode ends here, not at an
    /// op (transcript::end_rule). A repaint shows older cells with their OLD
    /// serials, so it does not end it; a bare newline changes no cell; and
    /// blanks are no line (a prompt begins with a row of them). The line may
    /// have left the screen before any repaint showed it.
    /// The same for an open block without a zone (transcript::unwritten_since).
    fn note_written<'c>(&mut self, cells: impl Iterator<Item = &'c vt::Cell> + Clone) {
        let first = |serial: u32| cells.clone().filter(|c| c.span >= serial && c.span != 0 && c.ch != ' ').map(|c| c.span).min();
        if let Some(at) = self.scrollback.rule_open().and_then(first) {
            self.scrollback.end_rule();
            self.spans.end_rule(at, self.scrollback.last_serial());
        }
        if self.scrollback.unwritten_since().and_then(first).is_some() {
            self.scrollback.note_text();
        }
    }

    /// The grid row that the view is held by has become a line of the history:
    /// it is held by that from now on. Asked as rows arrive, for the
    /// transcript remembers the last of them only.
    fn held_row_landed(&mut self) {
        let Some(held) = self.held.as_mut() else {
            return;
        };
        if let Place::Row { nth, cut } = held.at {
            if cut == self.scrollback.rewraps() && cut % 2 == 0 {
                if let Some(l) = self.scrollback.landed(nth) {
                    held.at = Place::Line(l);
                }
            }
        }
    }

    fn apply_control(&mut self, c: Control) {
        match c {
            // A Beacon frame is the COMPLETE ESC ] 1936 ; ... ST -- feed it to the
            // SAME beacon parser the console path uses; it drives the zone/block
            // cut + span state on the scrollback and touches no cells (14.11.4).
            Control::Osc1936Raw { serial, frame } => {
                self.scrollback.feed_frame(&frame, serial);
                // H-4d: the cells the producer writes next carry `serial`;
                // they mean THIS state (after the frame) -- incl. the
                // structure (pre / table cell / rule) the tile rebuilds from.
                self.spans.note(serial, self.scrollback.span_tag());
                // BEACON.md 12.12: a program's `mark k=prog` names the tile
                // exactly as an OSC title does -- one `title`, latest wins
                // across both channels (the record stream keeps their order).
                if let Some(p) = self.scrollback.take_prog() {
                    self.title = p;
                }
            }
            Control::Title(t) => self.title = t,
            // The cwd report, forwarded raw (BEACON.md 12.11): the transcript's
            // one decoder applies it, as on the console path.
            Control::Osc7Raw(body) => self.scrollback.apply_cwd_report(&body),
            Control::Bell => self.bell = true,
            Control::Exit(code) => {
                self.exit = Some(code);
                self.hold.cut();
            }
            // The down-channel resize was applied on the pts: the next
            // CellDiff is the producer's repaint of the whole grid.
            Control::WinsizeAck => self.resize_acked = true,
            // The erased rows arrived first, as history. An erase claimed on
            // the alt screen is not the normal screen's, whatever the
            // producer says.
            Control::ScreenErased => {
                if self.mode == ScreenMode::Normal {
                    self.pinned = true;
                    self.scrollback.note_screen_erased();
                }
            }
            // The frame's records apply as they arrive; only the paint waits.
            Control::SyncBegin => self.hold.open(),
            Control::SyncEnd => self.hold.close(),
            // The session owns binding validation; the visual transcript has no authority.
            Control::TerminalBinding(_) => {},
        }
    }

    /// Resize the tile (halcyond drives geometry, 14.11.6): the grid reshapes
    /// now; the kaua-term replies with a full CellDiff. The scrollback is
    /// flow-based and reflows at layout, so it takes no dims here.
    pub fn resize(&mut self, cols: usize, rows: usize) {
        // The normal screen reflows (the transcript's content model: a
        // soft-wrapped row is half of one logical line); the alt screen is
        // the TUI's to repaint, and so is its last frame while the normal
        // screen's repaint is still on its way: no row of that frame left
        // the normal screen's grid. The rows the reflow drops have left the
        // grid now; the producer's ScrollOff delivers those not here already
        // later, and must not count them as leaving twice. A new width
        // re-cuts every line of the producer's main screen, beneath the alt
        // screen too; the rows that are here already go before it does, for no
        // count finds them in the new cut.
        let reflow = self.normal_screen_shown();
        let recut = cols != self.grid.dims().0;
        if reflow && recut {
            let over = self.over();
            self.grid.drop_top(over, self.scrollback.holds_fragment());
            self.scrollback.note_grid_shed(over);
        }
        let shed = self.grid.resize(cols, rows, reflow);
        self.scrollback.note_grid_shed(shed);
        if recut {
            self.scrollback.note_grid_recut();
        }
        self.let_go();
    }

    /// The grid shows the normal screen: the tile's mode, and the producer's
    /// repaint of that screen has landed (until then the grid still shows
    /// the full-screen app's last frame, and Esc is still the app's).
    pub fn normal_screen_shown(&self) -> bool {
        self.mode == ScreenMode::Normal && !self.screen_pending
    }

    /// The grid holds a frame of the normal screen: the live one, or its last
    /// while a full-screen app's first paint is on its way. The render paints
    /// by this; the keys and the reflow ask `normal_screen_shown`.
    pub fn holds_normal_frame(&self) -> bool {
        (self.mode == ScreenMode::Normal) != self.screen_pending
    }

    /// Whether a key goes to the transcript, not the program: any press or
    /// repeat while it is inspected, before that only the press that begins it
    /// (`begins`), and the repeats of a key that went there when pressed.
    pub fn modal_key(&mut self, code: u16, rune: u32, mods: u16, value: u32) -> bool {
        let begins = self.begins(code, rune, mods, value);
        self.key_here.takes(code, value, begins, self.reader.is_some())
    }

    /// Whether a key begins an inspection: Esc's press on the normal screen,
    /// `inspects`' on any.
    pub fn begins(&self, code: u16, rune: u32, mods: u16, value: u32) -> bool {
        self.reader.is_none()
            && value == 1
            && (inspects(code, mods) || (self.normal_screen_shown() && rune == 0x1b))
    }

    /// Whether the paint due at `now` waits for the program to close its
    /// frame. What a reader sees shows none of it, and never waits.
    pub fn holds(&mut self, now: u64) -> bool {
        self.reader.is_none() && self.hold.holds(now)
    }

    /// Whether a paint is waiting so.
    pub fn waits(&self) -> bool {
        self.reader.is_none() && self.hold.waiting()
    }

    /// `Some(code)` once the hosted child has exited (the teardown trigger,
    /// 14.11.10).
    pub fn exited(&self) -> Option<i32> {
        self.exit
    }

    /// A command is running in the tile (14.3, 14.5). A shell that is left with
    /// `exit` marks that as a command that began and never as one that ended, so
    /// the transcript alone says it runs on in a program that is gone.
    pub fn running(&self) -> bool {
        self.fate == crate::chrome::Fate::Live && self.scrollback.running()
    }

    /// Take + clear the pending bell affordance (the render rings it once).
    pub fn take_bell(&mut self) -> bool {
        core::mem::replace(&mut self.bell, false)
    }

    /// Does this tile paint a caret at all, before section 10's blink is
    /// applied? The grid's own cursor visibility (the child's DECTCEM, which
    /// 14.7 keeps as the policy across a focus loss) AND 14.6's rule that a
    /// retained tile has no caret under the Instrument profile.
    ///
    /// Public because the blink's DIRTY rule needs exactly this question: a
    /// step that no tile can show must not repaint anything. `render` asks it
    /// too, so the two cannot answer differently -- the alternative was a
    /// second copy of the conjunction in the session loop, which is the shape
    /// that has to be re-pointed by hand every time the painter's rule moves.
    pub fn paints_caret(&self, inst: bool) -> bool {
        self.reader.is_none() && self.grid.cursor().2 && !(inst && self.fate != crate::chrome::Fate::Live)
    }

    /// Advance the caret's blink step; true when the tile must be repainted
    /// to show it.
    ///
    /// The phase is stored unconditionally but only a tile that CAN show the
    /// step asks for a repaint. Storing it either way matters: a tile whose
    /// cursor is hidden while the step passes would otherwise keep the phase
    /// it last painted with, and light up out of step the moment the child
    /// shows its cursor again.
    pub fn set_caret_on(&mut self, on: bool, inst: bool) -> bool {
        let repaint = self.caret_on != on && self.paints_caret(inst);
        self.caret_on = on;
        repaint
    }

    /// Lay the flow for a view `w` wide and `viewh` high, with `ended` more at
    /// its end; of a still copy, with the `tail` that its reader has.
    fn flow(&mut self, w: usize, viewh: i32, ended: i32, tail: Option<&Block>, sheet: &Sheet, gs: &mut GlyphSource) -> Flow {
        let widthi = w as i32;
        // PL-4: the live grid renders PROPORTIONALLY as the normal-mode tail
        // (HALCYON 14.13) -- its soft-wrapped rows joined into logical lines
        // and re-wrapped at the tile width, replacing the fixed mono grid.
        // Laid only through the content rows so a screen of trailing blanks
        // below the prompt is not painted (the bottom-anchored view would else
        // float the prompt mid-tile). `prov` maps a grid row -> (logical line,
        // start col).
        let (own, prov) = tail.is_none().then(|| self.live_block()).unzip();
        let live_b = tail.or(own.as_ref()).unwrap();
        // 7.7: the indicator's lane is reserved INSIDE the viewport on
        // overflow, so the layout width follows the last frame's decision
        // and a flip re-lays once, here. Stable, because narrowing never
        // shortens wrapped content: what overflows at the full width
        // overflows at the narrower one, and what fits at the narrower fits
        // at the full. Nothing under legacy (the lane is 0).
        let lane = crate::indicator::lane(sheet);
        let mut passes = 0u8;
        let (lay_w, live_lb, total, tail_gap, content_h) = loop {
            passes += 1;
            let lay_w = widthi - if self.lane { lane } else { 0 };
            // The history and the tail are ONE flow, so that a row which leaves
            // the screen keeps its place. After a clear the tail is a page of
            // its own.
            self.laid_last += self.sync_heights(lay_w, live_b, sheet, gs);
            // All its lines, for a click finds its cell among them, and no
            // picture: one can be taller than the view.
            let live_lb = self.lay_tail(live_b, lay_w, sheet, gs, View::Text, None);
            self.laid_last += 1;
            self.laid_lines_last += live_lb.lines.len();
            // The exact content height from the cached heights: the top
            // padding, every block, the tail, and the bottom padding.
            let total = self.heights.iter().fold(sheet.pad_top, |y, at| y + at.height);

            // HALCYON 14.13: after a clear the live tail starts where a fresh
            // tile's does -- under its own top padding, the history ending at
            // the view's top edge with a full view reserved below it --
            // whatever the typeface metrics. A tile with no history is laid
            // that way already.
            let pin = self.pinned && total > sheet.pad_top;
            let tail_gap = if pin { sheet.pad_top } else { 0 };
            let natural = total
                + tail_gap
                + live_lb.height
                + ended
                + sheet.pad_bottom;
            let content_h = if pin {
                natural.max(viewh + total)
            } else {
                natural
            };
            let overflow = content_h > viewh;
            if lane == 0 {
                // No indicator on this sheet (legacy, or a switch back to
                // it): the flag clears so a later Instrument sheet decides
                // afresh rather than inheriting a stale reservation.
                self.lane = false;
                break (lay_w, live_lb, total, tail_gap, content_h);
            }
            if overflow == self.lane {
                break (lay_w, live_lb, total, tail_gap, content_h);
            }
            // BOUNDED (r2 B-F1): the loop rested on "narrowing never
            // shortens", and a layout rule that was not monotone in the
            // width spun it forever -- the renderer never presented again.
            // When the two widths disagree the lane WINS: a reserved lane
            // over content that fits paints no thumb and costs 8 px; an
            // unreserved one over content that overflows hides the thumb.
            // Pass 2 laid with the lane is final; pass 2 laid without it
            // lays once more WITH it (pass 3), which is final by the same
            // rule -- and the next frame starts from the lane, so the
            // picture is stable across frames, never a per-frame flip.
            if passes >= 2 {
                if self.lane {
                    break (lay_w, live_lb, total, tail_gap, content_h);
                }
                self.lane = true;
                continue;
            }
            self.lane = overflow;
        };
        self.lane_passes = passes;
        let cut = !live_lb.keeps(0, live_lb.height);
        let live_b = own.filter(|_| cut);
        Flow { width: lay_w, live: live_lb, live_b, cut, prov: prov.unwrap_or_default(), total, tail_gap, height: content_h }
    }

    /// The line in the tail of the `nth` row that leaves the grid, counted in `cut`;
    /// `prov` says where the grid's rows are there. One that has left the grid and is
    /// held as half of a line goes on in the first row. None when the grid was cut
    /// anew since.
    fn row_in(&self, prov: &[(usize, usize, usize)], nth: u64, cut: u64) -> Option<(usize, usize)> {
        if cut != self.scrollback.rewraps() || cut % 2 != 0 {
            return None;
        }
        let g = nth.saturating_sub(self.scrollback.first_row());
        let g = usize::try_from(g).unwrap_or(usize::MAX).min(prov.len().checked_sub(1)?);
        prov.get(g).map(|p| (p.0, p.1))
    }

    /// How far above the end of `flow` the view that `was` describes stands now, and
    /// what was laid to know it, with its block's key. A line that has left the
    /// history takes the view to the oldest one. Rows of a grid that is cut anew
    /// have no number to be found by: the view keeps its distance from the end.
    fn held_at(&self, was: &Held, flow: &Flow, viewh: i32, view: View, sheet: &Sheet, gs: &mut GlyphSource)
        -> (i32, Option<(u64, LaidBlock)>) {
        let mut laid = None;
        let place = match was.at {
            Place::Line(l) => {
                self.block_where(sheet, |_, b| b.id == l.block).and_then(|(rel, key, b, at)| {
                    let lb = self.lay_at(b, at, flow.width, sheet, gs, view, Some((l.item, l.row)));
                    let place = piece_at(&lb, l.item, l.row, was.col).map(|(y, h)| (rel + y, h));
                    laid = Some((key, lb));
                    place
                })
            }
            Place::Row { .. } | Place::Tail { .. } => {
                let at = match was.at {
                    Place::Tail { item, row } => Some((item, row)),
                    Place::Row { nth, cut } => self.row_in(&flow.prov, nth, cut),
                    Place::Line(_) => None,
                };
                let Some((y, h)) = at.and_then(|(item, row)| piece_at(&flow.live, item, row, was.col)) else {
                    return (was.scroll_up, None);
                };
                Some((flow.total + flow.tail_gap + y, h))
            }
        };
        (flow.height - viewh - place.map_or(0, |(y, h)| y + was.edge(h)), laid)
    }

    /// What stands over the view, and the last line of a program that ended.
    fn ends(&self, sheet: &Sheet, gs: &mut GlyphSource) -> (i32, Option<(i32, i32)>) {
        // HALCYON-INSTRUMENT 14.6, under the Instrument profile only (the
        // legacy affordance is byte-identical): a DISCONNECTED tile's body
        // is prepended a notice strip, so the view starts below it; an
        // ENDED tile's content grows by its final line.
        let inst = sheet.profile == libhalcyon::instrument::Profile::Instrument;
        match self.fate {
            crate::chrome::Fate::Disconnected if inst => (notice_strip_h(sheet, gs), None),
            crate::chrome::Fate::Ended(code) if inst => (0, Some((code, ended_line_h(sheet, gs)))),
            _ => (0, None),
        }
    }

    /// A view at the end of the text is held by nothing: a step from there counts
    /// from the end, whatever held the view before it was taken there.
    pub fn at_the_end(&mut self) {
        self.held = None;
        if let Some(r) = self.reader.as_mut() {
            r.still.held = None;
        }
    }

    /// Paint the tile into `cart` (HALCYON.md 14.11.3). Returns the total
    /// content height in px (for scroll clamping by the caller).
    ///
    /// A normal-screen frame (`holds_normal_frame`): the scrollback flow
    /// renders above, the live grid's content rows as the tail at the bottom,
    /// proportional, soft-wrapped rows joined; the content is bottom-anchored,
    /// raised by `scroll_up` px (0 = the grid sits at the view bottom, history
    /// off the top; scrolling up reveals history). An app's frame (the alt
    /// screen, and its last frame until the normal screen's repaint lands):
    /// the grid alone, full-tile from the top-left, scrollback frozen +
    /// hidden. The `cart` is `reset()` first, so the caller passes one reusable
    /// display list. Grid glyphs come from FACE_MONO (the tile is a terminal);
    /// the scrollback flows through the proportional `layout_block`/`paint_block`
    /// exactly as the console transcript does.
    ///
    /// Layout is windowed: the history's heights come from the cache (a block
    /// is laid for its height when it changes), the exact content height and
    /// every block's screen-y follow from them, and only the blocks
    /// intersecting the view are laid out, each dropped after it renders. Of
    /// those only the rows in view are held, whatever the history holds and
    /// wherever the view scrolled; of the live screen's block all the lines, for
    /// the click finds its cell among them.
    ///
    /// `scroll_up` is the view's offset from the bottom, in pixels. While the
    /// transcript is inspected the still copy is painted, with its selection and
    /// its caret, which drags the view so that it shows, or goes with a view that
    /// was moved (Helix: the view follows the cursor). The clamped result is
    /// written back.
    ///
    /// However long the history, a frame needs memory for what it shows: a
    /// layout keeps the rows in view and lets the others go (`View`), and the
    /// paint goes onto the canvas as it comes. So a session whose account is at
    /// its limit goes on showing its tiles.
    pub fn render(
        &mut self,
        cart: &mut Cartoon,
        w: usize,
        h: usize,
        gs: &mut GlyphSource,
        sheet: &Sheet,
        scroll_up: &mut i32,
    ) -> i32 {
        self.render_onto(&mut Canvas::list(cart), w, h, gs, sheet, scroll_up)
    }

    /// The same, onto a frame's canvas.
    pub fn render_onto(
        &mut self,
        to: &mut Canvas<'_>,
        w: usize,
        h: usize,
        gs: &mut GlyphSource,
        sheet: &Sheet,
        scroll_up: &mut i32,
    ) -> i32 {
        self.keep_up();
        let content_h = if self.reader.is_none() {
            self.paint_frame(to, w, h, gs, sheet, scroll_up, None)
        } else {
            self.in_reader(|i, t| {
                i.show(&t.scrollback, scroll_up);
                let content_h = t.paint_frame(to, w, h, gs, sheet, scroll_up, Some(&mut *i));
                i.shown(*scroll_up, t.painted.shape);
                content_h
            })
            .unwrap_or(0)
        };
        to.paint(&gs.packer.store);
        content_h
    }

    #[allow(clippy::too_many_arguments)]
    fn paint_frame(
        &mut self,
        to: &mut Canvas<'_>,
        w: usize,
        h: usize,
        gs: &mut GlyphSource,
        sheet: &Sheet,
        scroll_up: &mut i32,
        mut reader: Option<&mut Inspection>,
    ) -> i32 {
        to.cart.reset();
        // The last frame's tail: this one's takes its room.
        self.live_laid = None;
        // HALCYON-INSTRUMENT 14.7 under the Instrument profile: the raw
        // application grid fills the content rect in `terminal_bg`, the
        // right/bottom remainder included (the grid rounds down to whole
        // cells); the rich document sits on `open` (the sheet's ground),
        // and the legacy pane keeps its surface in both modes.
        let inst = sheet.profile == libhalcyon::instrument::Profile::Instrument;
        let ground = if inst && !self.holds_normal_frame() {
            sheet.theme.terminal.bg
        } else {
            sheet.ground
        };
        to.cart.ops.push(Op::Clear { color: ground });
        let (_cw, cell_h, _base) = gs.mono_cell();
        let grid_h = self.grid.dims().1 as i32 * cell_h;
        self.laid_last = 0;
        self.laid_lines_last = 0;
        self.laid_items_last = 0;
        self.frame.clear();
        let (top, ended_line) = self.ends(sheet, gs);

        if !self.holds_normal_frame() {
            // The tail is the mono grid -- the app's last frame too, until the
            // normal screen's repaint lands. It has no place in `frame`, so a
            // click there is the app's or nobody's.
            paint_grid(to, &self.grid, 0, top, gs, sheet, ground);
            if top > 0 {
                paint_notice_strip(to, w, top, sheet, gs);
            }
            return grid_h + top;
        }

        // A clear made the screen a page of its own, and output has filled that. Until
        // the repaint it stays as it was painted: the rows that have left it are in
        // the history over the view, and the view would else go back for a frame to
        // what the clear took away.
        self.whole = self.pinned && *scroll_up == 0 && reader.is_none();

        let widthi = w as i32;
        let view_end = h as i32;
        let viewh = h as i32 - top;
        let tail = reader.as_deref().map(|i| i.tail());
        let flow = self.flow(w, viewh, ended_line.map_or(0, |(_, lh)| lh), tail, sheet, gs);
        let (lay_w, tail_gap, content_h) = (flow.width, flow.tail_gap, flow.height);
        let shape = (lay_w, viewh, content_h.wrapping_add(self.shed));

        // A reader in the history stays where they are (HALCYON-INSTRUMENT
        // 7.7): the line they saw first is there again, whatever was said
        // since, however the rows above it are laid now; and what was moved
        // since then is moved from there.
        let held = self.held.take().filter(|_| *scroll_up > 0);
        let its = held.and_then(|was| match was.at {
            Place::Line(l) => self.block_where(sheet, |_, b| b.id == l.block).map(|(rel, ..)| rel),
            Place::Row { .. } | Place::Tail { .. } => None,
        });
        // The reader's caret drags the view where it went, and the wheel moves that on.
        let mut line = None;
        if let Some(i) = reader.as_deref().filter(|i| i.leads(shape)) {
            let sb = &self.scrollback;
            let by = i.key_of(sb, i.caret_part(sb).unwrap_or(Part::Tail)).and_then(|key| match key {
                GRID_KEY => Some(flow.total + tail_gap),
                key => self.block_where(sheet, |k, _| k == key).map(|b| b.0),
            });
            let mut lays = 0;
            let at = i.caret_line(sb, sheet, gs, |w, gs| {
                lays += 1;
                self.lay_want(w, lay_w, sheet, gs)
            });
            line = by.zip(at).map(|(by, (y, lh))| (by + y, lh));
            self.laid_last += lays;
        }
        let turned = reader.as_deref().map_or(0, |i| i.turned(*scroll_up));
        let within = |su: i32| su.clamp(0, (content_h - viewh).max(0));
        let dragged = |su: i32| {
            let there = line.map_or(su, |(y, lh)| {
                bring_into_view(within(su.saturating_sub(turned)), content_h - y - lh, lh, viewh)
            });
            within(if line.is_some() { within(there).saturating_add(turned) } else { there })
        };
        let mut found: Option<(u64, LaidBlock)> = None;
        if let Some(was) = held {
            let moved = scroll_up.saturating_sub(was.scroll_up);
            // The rows that show if only the wheel and the caret move the block.
            let view = its.map_or(View::NONE, |rel| {
                let ends = content_h - view_end - rel;
                let y = dragged(was.y.saturating_add(moved).saturating_add(ends)).saturating_sub(ends);
                View::Rows(y.saturating_neg(), view_end.saturating_sub(y))
            });
            let (now, laid) = self.held_at(&was, &flow, viewh, view, sheet, gs);
            *scroll_up = now.saturating_add(moved);
            self.laid_last += laid.is_some() as usize;
            found = laid;
        }
        *scroll_up = dragged(*scroll_up);
        let su = *scroll_up;
        let Flow { live: live_lb, live_b, cut, prov, .. } = flow;
        let y0 = top
            + if content_h <= viewh {
                0
            } else {
                viewh - content_h + su
            };

        // Bottom-anchor [scrollback][grid]: walk the blocks by their cached
        // heights, laying out + rendering only those that intersect the view.
        let mut y = y0 + sheet.pad_top;
        // The first line of text or picture in the view, to hold it by.
        let holds = su > 0;
        let held_by = |p: Piece, y: i32, at: Place| Held {
            at,
            col: p.col,
            below: top - (y + p.y),
            y,
            tall: p.picture.map_or(0, |_| p.h),
            scroll_up: su,
        };
        let mut held: Option<Held> = None;
        // The live grid is the virtual trailing block (14.11.5), under GRID_KEY.
        let mut frame = core::mem::take(&mut self.frame);
        let mut end = y;
        for (key, _, at) in self.stands() {
            frame.push((key, end, at.height));
            end += at.height;
        }
        frame.push((GRID_KEY, end + tail_gap, live_lb.height));
        // The caret goes along with a view that was moved.
        if let Some(i) = reader.as_deref_mut().filter(|i| i.follows()) {
            i.come_along(&self.scrollback, &frame, (top, view_end), sheet, gs, |w, gs| self.lay_want(w, lay_w, sheet, gs));
        }
        self.frame = frame;
        let reader = reader.as_deref();
        let sb = &self.scrollback;
        let (mut blocks_laid, mut lines_laid, mut items_laid) = (0, 0, 0);
        for (n, (key, b, at)) in self.stands().enumerate() {
            if at.height > 0 && y + at.height >= 0 && y <= view_end {
                let found = found.take_if(|f| f.0 == key).map(|f| f.1);
                let lb = found.filter(|lb| lb.keeps(-y, view_end - y)).unwrap_or_else(|| {
                    blocks_laid += 1;
                    self.lay_at(b, at, lay_w, sheet, gs, View::Rows(-y, view_end - y), None)
                });
                debug_assert_eq!(lb.height, at.height, "a block's height is deterministic");
                if holds && held.is_none() {
                    held = first_piece(&lb, y, top).map(|p| {
                        held_by(p, y, Place::Line(LineAt { block: b.id, item: p.item, row: p.row }))
                    });
                }
                paint_block(to, &lb, y, gs);
                if let Some(i) = reader {
                    let part = if n < sb.frozen_blocks().len() { Part::Frozen(n) } else { Part::Open };
                    i.paint(sb, part, to, &lb, y, view_end, sheet, gs);
                }
                lines_laid += lb.lines.len();
                items_laid += b.items.len();
            }
            y += at.height;
        }
        self.laid_last += blocks_laid;
        self.laid_lines_last += lines_laid;
        self.laid_items_last += items_laid;
        // `y` is now the tail's screen-y.
        y += tail_gap;
        let again = live_b
            .as_ref()
            .or(reader.map(|i| i.tail()))
            .filter(|_| cut && y <= view_end)
            .map(|b| self.lay_tail(b, lay_w, sheet, gs, View::Rows(-y, view_end - y), None));
        self.laid_last += again.is_some() as usize;
        let shown = if cut { again.as_ref() } else { Some(&live_lb) };
        if holds && held.is_none() {
            held = first_piece(&live_lb, y, top).and_then(|piece| {
                let at = if reader.is_some() {
                    Place::Tail { item: piece.item, row: piece.row }
                } else {
                    let g = prov.iter().position(|p| p.0 == piece.item && p.1 == piece.row)?;
                    let nth = self.scrollback.first_row().saturating_add(g as u64);
                    Place::Row { nth, cut: self.scrollback.rewraps() }
                };
                Some(held_by(piece, y, at))
            });
        }
        self.held = held;
        if let Some(lb) = shown {
            paint_block(to, lb, y, gs);
            if let Some(i) = reader {
                i.paint(&self.scrollback, Part::Tail, to, lb, y, view_end, sheet, gs);
            }
        }
        drop(again);
        // The caret: ONE source of truth (the grid cursor), placed at the
        // proportional x of its character boundary (HALCYON 14.13; subsumes s2,
        // the stray cursor adrift from the rows). None while its row has left and
        // the repaint has not said where it is now.
        let (cr, cc, _) = self.grid.cursor();
        // Section 10's blink is the SECOND conjunct, and it is separate from
        // `paints_caret` on purpose: that predicate answers "is there a caret
        // here at all", which is what decides whether a blink step has to
        // repaint this tile, while `caret_on` answers "is it up right now".
        // Folding the two would make the dirty rule mark every tile at every
        // step, caret or no caret.
        let caret = reader.is_none() && self.paints_caret(inst) && self.caret_on;
        if caret {
            if let Some(&(item, row, start)) = cr.checked_sub(self.over()).and_then(|r| prov.get(r)) {
                let (cx, cy, chh) = caret_in_block(&live_lb, item, row, start + cc, sheet);
                to.cart.ops.push(Op::Rect {
                    x: cx,
                    y: y + cy,
                    w: sheet.mark_w as u32,
                    h: chh as u32,
                    color: sheet.accent,
                });
            }
        }
        // 14.6: the ended tile's final line after the tail, `Process ended
        // \u{b7} exit n` in Sans 12 `secondary`; the disconnected tile's
        // notice strip over the top of the view.
        if let Some((code, lh)) = ended_line {
            let ly = y + live_lb.height;
            if ly + lh >= 0 && ly <= view_end {
                paint_ended_line(to, code, ly, sheet, gs);
            }
        }
        if top > 0 {
            paint_notice_strip(to, w, top, sheet, gs);
        }
        // 7.7: the position indicator, over everything, only while the
        // content overflows (the lane it sits in is already reserved).
        if self.lane {
            let scroll = (content_h - viewh) - su;
            if let Some((x, y, tw, th)) =
                crate::indicator::thumb_rect(widthi, top, viewh, content_h, scroll, sheet)
            {
                to.cart.ops.push(Op::Rect {
                    x,
                    y,
                    w: tw as u32,
                    h: th as u32,
                    color: sheet.inst.dim,
                });
            }
        }
        // Cache this frame's proportional tail for the click inverse (`y` is the
        // tail's screen-y). Moved in AFTER every read above (`live_lb` / `prov`
        // are done being borrowed); `grid_click` inverts through it until the next
        // render replaces it. A still tail has no grid behind it.
        self.live_laid = reader.is_none().then_some((live_lb, prov, y));
        self.painted = Painted {
            width: lay_w,
            shape,
            up: su,
            open: self.scrollback.open_block().id,
        };
        self.note_painted_grid();
        self.whole = false;
        content_h
    }

    /// Drop every cached height: a SHEET change (a display scale change,
    /// HALCYON-SCALE 6) re-sizes every block at the same width, which the
    /// width key alone cannot see.
    pub fn invalidate_heights(&mut self) {
        self.let_go();
        self.lay_anew();
    }

    /// Bring the cache in line with the scrollback at `width`, the live screen
    /// `live` behind it: a width change invalidates everything; blocks evicted
    /// at the front drop off, and what is left stays as it was laid; a block is
    /// laid ONCE for its height and dropped, and again only when something it
    /// depends on has changed, a picture in it too. Returns the number
    /// of blocks laid out.
    fn sync_heights(&mut self, width: i32, live: &Block, sheet: &Sheet, gs: &mut GlyphSource) -> usize {
        if self.heights_width != width {
            self.heights.clear();
            self.heights_width = width;
        }
        let media = Some(&self.media);
        let (frozen, open) = (self.scrollback.frozen_blocks(), self.scrollback.open_block());
        let block = |i: usize| frozen.get(i).unwrap_or(open);
        while let Some(at) = self.heights.pop_front_if(|at| at.id < block(0).id) {
            self.shed = self.shed.wrapping_add(at.height);
        }
        // A badge stands in the history once no row of its zone is left on
        // the screen, whose first row names the oldest zone that has one.
        let badge = |b: &Block| b.failed().filter(|_| live.first_zone.is_none_or(|z| b.id < z));
        let mut from = match self.heights.front() {
            Some(at) if at.id == block(0).id => at.from.clone(),
            _ => Edge::default(),
        };
        let n = frozen.len() + 1;
        // From the end, behind each block: the first that shows anything, and
        // the first that ends the empty rows there, by a row that says
        // something or by a badge (`n`: the live screen has to say).
        let mut behind = alloc::vec![(n, n); n];
        let (mut shows, mut says) = (n, n);
        for i in (0..n).rev() {
            behind[i] = (shows, says);
            let b = block(i);
            let was = self.heights.get(i).filter(|at| at.id == b.id && at.rev == b.rev);
            let badged = badge(b).is_some() || !b.badges.is_empty();
            if badged || !was.map_or_else(|| b.items.iter().all(blank_line), |at| at.empty) {
                says = i;
            }
            if badged || !b.items.is_empty() {
                shows = i;
            }
        }
        let (mut laid, mut items, mut walked) = (0, 0, 0);
        for i in 0..n {
            let b = block(i);
            let (shows, says) = behind[i];
            let was = self.heights.get(i).filter(|at| at.id == b.id);
            // Where it ends, when nothing that it was laid from has changed but the part of a
            // pixel that it begins at: a picture above it moves it by one.
            let ends = was
                .filter(|at| !at.stale && at.rev == b.rev && at.badge == badge(b))
                .and_then(|at| crate::layout::moved(&from, &at.from, at.height, &at.to));
            let next = [shows, says].map(|j| (j < n).then(|| (block(j).id, block(j).rev)));
            // Whether a picture comes next, for `lead` asks that of the first row behind.
            let as_it_was = |j: usize| self.heights.get(j).is_some_and(|at| at.id == block(j).id && !at.stale);
            let lead = match was {
                _ if badge(b).is_some() => Lead::default(),
                Some(at) if ends.is_some() && at.next == next && says < n && as_it_was(shows) => at.lead.clone(),
                _ => {
                    let empty = (shows < says).then(|| Lead::rows(block(shows)).next()).flatten();
                    let said = if says < n { Some(block(says)) } else { Some(live).filter(|_| !self.pinned) };
                    let rows = empty.into_iter().chain(said.into_iter().flat_map(Lead::rows));
                    Lead::of(b, rows.inspect(|_| walked += 1), sheet, gs, media)
                }
            };
            let ends = ends.filter(|_| was.is_some_and(|at| at.lead == lead));
            if let Some((height, to)) = ends {
                let at = &mut self.heights[i];
                (at.next, at.from, at.height, at.to) = (next, from, height, to);
            } else {
                let empty = b.items.iter().all(blank_line);
                let (lb, to) = lay(b, width, sheet, gs, media, &from, &lead, badge(b), View::NONE, None);
                laid += usize::from(!b.items.is_empty());
                items += b.items.len();
                let at = Stand { id: b.id, rev: b.rev, items: b.items.len() as u32, badge: badge(b), empty, from, lead, next, height: lb.height, to, stale: false };
                match self.heights.get_mut(i) {
                    Some(old) => *old = at,
                    None => self.heights.push_back(at),
                }
            }
            from = self.heights[i].to.clone();
        }
        self.heights.truncate(n);
        self.walked_last = walked;
        self.laid_items_last += items;
        laid
    }
}

/// H-4d: the frame key of the live grid, the virtual trailing block; a reader's
/// view of it has the same.
pub const GRID_KEY: u64 = crate::inspect::TAIL_KEY;

/// `scroll_up`, moved no further than it takes to bring a row into a view of
/// `viewh`: the row is `h` high and ends `from_bottom` above the content's end.
/// One that is higher than the view fills it, and the view moves freely in it.
pub fn bring_into_view(scroll_up: i32, from_bottom: i32, h: i32, viewh: i32) -> i32 {
    let top = from_bottom.saturating_add(h).saturating_sub(viewh);
    scroll_up.clamp(from_bottom.min(top), from_bottom.max(top))
}

/// Paint the live grid's cells at screen origin `(x0, y0)` (a mono
/// cell store: per-cell bg rect when it differs from the ground, then the glyph,
/// then the underline; the block cursor beam last). Out-of-range is impossible
/// -- `Grid::row` and `Grid::cursor` are already clamped (grid.rs), the tile
/// trust boundary (14.11.12).
/// PL-4b: the logical column of laid line `line` under block-relative x `x` --
/// the seg whose [x, x_end) contains it, then the glyph cell within it (each
/// glyph owns the pixels up to the next one's pen). None past the content: a click beyond the last
/// glyph, or in a gap between runs, hits no cell (so no run).
fn col_at_x(line: &LaidLine, x: i32) -> Option<usize> {
    let seg = line.segs.iter().find(|s| x >= s.x && x < s.x_end)?;
    let (mut end, mut col, mut next) = (seg.x, seg.src_col as usize, seg.src_col as usize);
    for g in line.glyphs_of(seg) {
        col = next;
        end += g.advance;
        if end > x {
            break;
        }
        next += 1 + g.after as usize;
    }
    Some(col)
}

/// PL-4b: the inverse of `prov` -- the grid (row, col-in-row) that logical
/// column `col` of laid line (`item`, `row`) came from. The joined rows of one
/// logical line hold disjoint column ranges ([start, start+cols)), so at most
/// one row matches; the rows of one rebuilt table (the lines of one pre) share
/// the item and are told apart by `row` -- matching on the item alone named
/// the FIRST row for every click on the structure. None if no row covers it.
fn prov_inverse(
    prov: &[(usize, usize, usize)],
    item: usize,
    row: usize,
    col: usize,
    cols: usize,
) -> Option<(usize, usize)> {
    for (r, &(it, rw, start)) in prov.iter().enumerate() {
        if it == item && rw == row && start <= col && col < start + cols {
            return Some((r, col - start));
        }
    }
    None
}

/// HALCYON-INSTRUMENT 14.6 (logical): the state texts' size (Sans 12), the
/// notice strip's minimum height (32) and its paddings (8 / 12).
const STATE_PX: f32 = 12.0;
const NOTICE_MIN_H: i32 = 32;
const NOTICE_PAD_Y: i32 = 8;
const NOTICE_PAD_X: i32 = 12;
pub const NOTICE_TEXT: &str = "Connection lost. The last output is preserved.";

fn state_line(gs: &mut GlyphSource, sheet: &Sheet) -> (i32, i32) {
    let px = sheet.px(STATE_PX);
    gs.line_metrics(FACE_BODY, px)
        .map(|m| (m.ascent, m.ascent + m.descent))
        .unwrap_or((10, 14))
}

/// The disconnected tile's strip height: at least 32, else the line box
/// plus its two paddings.
pub fn notice_strip_h(sheet: &Sheet, gs: &mut GlyphSource) -> i32 {
    let (_, lh) = state_line(gs, sheet);
    sheet.ipx(NOTICE_MIN_H).max(lh + 2 * sheet.ipx(NOTICE_PAD_Y))
}

/// The ended tile's final line height: its line box plus the block gap.
pub fn ended_line_h(sheet: &Sheet, gs: &mut GlyphSource) -> i32 {
    let (_, lh) = state_line(gs, sheet);
    lh + sheet.block_gap
}

/// `Process ended \u{b7} exit n` at `y`, in `secondary`, at the text inset.
fn paint_ended_line(to: &mut Canvas<'_>, code: i32, y: i32, sheet: &Sheet, gs: &mut GlyphSource) {
    let px = sheet.px(STATE_PX);
    let (asc, _) = state_line(gs, sheet);
    let mut text = String::from("Process ended \u{b7} exit ");
    let _ = core::fmt::write(&mut text, format_args!("{}", code));
    paint_text(to, gs, px, &text, (sheet.pad_x, y + sheet.block_gap + asc), sheet.inst.secondary);
}

/// `text` in the body face; how wide it is. As `layout::paint_glyphs` when the glyph store is full.
fn paint_text(to: &mut Canvas<'_>, gs: &mut GlyphSource, px: f32, text: &str, (x, baseline): (i32, i32), color: u32) -> i32 {
    let (mut refs, mut w) = gs.shape_run(FACE_BODY, px, text.chars());
    if gs.crowded() && to.paints() {
        to.paint(&gs.packer.store);
        gs.regen();
        (refs, w) = gs.shape_run(FACE_BODY, px, text.chars());
    }
    if !refs.is_empty() {
        to.cart.push_glyphs(gs.gen(), x, baseline, color, &refs);
    }
    w
}

/// The disconnected tile's notice strip over the top `h` rows: `header`
/// ground, a 1 px `separator` below, the `error` `!` then the text in
/// `secondary`, at the strip's paddings, vertically centred.
fn paint_notice_strip(to: &mut Canvas<'_>, w: usize, h: i32, sheet: &Sheet, gs: &mut GlyphSource) {
    let i = &sheet.inst;
    to.cart.ops.push(Op::Rect {
        x: 0,
        y: 0,
        w: w as u32,
        h: h.max(0) as u32,
        color: i.header,
    });
    let hair = sheet.hairline.max(1);
    to.cart.ops.push(Op::Rect {
        x: 0,
        y: (h - hair).max(0),
        w: w as u32,
        h: hair as u32,
        color: i.separator,
    });
    let px = sheet.px(STATE_PX);
    let (asc, lh) = state_line(gs, sheet);
    let base = (h - lh) / 2 + asc;
    let x = sheet.ipx(NOTICE_PAD_X);
    let bw = paint_text(to, gs, px, "!", (x, base), i.error);
    paint_text(to, gs, px, NOTICE_TEXT, (x + bw + sheet.ipx(NOTICE_PAD_Y), base), i.secondary);
}

fn paint_grid(
    to: &mut Canvas<'_>,
    grid: &Grid,
    x0: i32,
    y0: i32,
    gs: &mut GlyphSource,
    sheet: &Sheet,
    ground: u32,
) {
    let (cw, ch, base) = gs.mono_cell();
    let (cols, rows) = grid.dims();
    let mut refs = Vec::with_capacity(1);
    for r in 0..rows {
        let cy = y0 + r as i32 * ch;
        for c in 0..cols {
            to.flow(&gs.packer.store);
            let cell = grid.row(r)[c];
            let cx = x0 + c as i32 * cw;
            let (fg, bg) = if cell.attrs & ATTR_REVERSE != 0 {
                (cell.bg, cell.fg)
            } else {
                (cell.fg, cell.bg)
            };
            // Both arms, matching the transcript's identical test: a cell that
            // never set a background carries the vt pen's default, which is
            // `[terminal] bg` and which a theme may set apart from the pane
            // ground. Testing only `sheet.ground` made a tile emit a Rect for
            // EVERY cell under such a theme (cols x rows per frame) where the
            // intent is "only cells with an explicit background" -- and painted
            // that terminal ground over the pane's, so the same content
            // rendered differently in a tile than in the console transcript.
            if bg != ground && bg != sheet.theme.terminal.bg {
                to.cart.ops.push(Op::Rect {
                    x: cx,
                    y: cy,
                    w: cw as u32,
                    h: ch as u32,
                    color: bg,
                });
            }
            if cell.ch != ' ' && cell.ch != '\0' {
                // The GRID mono (advance 10 at 100%): a full-screen program
                // owns its cells at the pts geometry, not the document's
                // island size. An SGR italic is the true Italic cell under
                // Instrument (the Regular's under legacy, where the role
                // resolves to it -- 7.2).
                let face = if cell.attrs & ATTR_ITALIC != 0 {
                    sheet.face_mono_italic
                } else {
                    FACE_MONO
                };
                let glyph = crate::layout::LaidGlyph { ch: cell.ch, advance: cw, phase: 0, after: 0 };
                crate::layout::paint_glyphs(to, gs, (face, sheet.mono_grid_px), &[glyph], (cx, cy + base), fg, &mut refs);
            }
            if cell.attrs & ATTR_UNDERLINE != 0 {
                to.cart.ops.push(Op::Rect {
                    x: cx,
                    y: cy + ch - sheet.hairline,
                    w: cw as u32,
                    h: sheet.hairline as u32,
                    color: fg,
                });
            }
        }
    }
    let (curx, cury, vis) = grid.cursor();
    if vis {
        to.cart.ops.push(Op::Rect {
            x: x0 + curx as i32 * cw,
            y: y0 + cury as i32 * ch,
            w: sheet.mark_w as u32,
            h: ch as u32,
            color: sheet.accent,
        });
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::layout::{daylight_sheet, layout_block, layout_block_media};
    use crate::modeview::DisplayMode;
    use crate::transcript::{Item, OPEN_BLOCK_MAX_COST, STILL_MIN_COST};
    use alloc::vec;
    use alloc::vec::Vec;
    use libhalcyon::theme::DAYLIGHT;
    use vt::Cell;

    fn cell(ch: char) -> Cell {
        Cell {
            ch,
            fg: 0x00FF00,
            bg: 0,
            attrs: 0,
            span: 0,
        }
    }

    fn tile() -> Tile {
        Tile::new(20, 4, vt::BONFIRE)
    }

    /// `rows` left the screen of `t`: each as wide as that, as the producer has them.
    fn scrolled(t: &Tile, wrapped: Vec<bool>, mut rows: Vec<Vec<Cell>>) -> Record {
        let cols = t.grid.dims().0;
        rows.iter_mut().for_each(|r| r.resize(cols.max(r.len()), cell(' ')));
        Record::ScrollOff { rows, wrapped }
    }

    /// The repaint that the producer sends behind them, of a screen that looks as before.
    fn unchanged(t: &Tile) -> Record {
        let (r, c, seen) = t.grid.cursor();
        Record::CellDiff {
            changed: Vec::new(),
            cursor: (r as u16, c as u16, seen),
            wrapped: t.grid.wrapped().to_vec(),
            top_continues: t.scrollback.holds_fragment(),
        }
    }

    #[test]
    fn a_history_that_stops_growing_keeps_what_it_has() {
        let mut t = tile();
        let share = 8 << 20;
        t.set_content_budget(share);
        let feed = |t: &mut Tile, rows: usize| {
            for _ in 0..rows {
                let row: Vec<Cell> = (0..128).map(|_| cell('x')).collect();
                t.scrollback.push_scrolled_rows(&[row], &[false], &SpanMap::new());
            }
        };
        let whole = |t: &Tile| {
            let s = &t.scrollback;
            (s.rows_dropped(), s.frozen_blocks().len(), s.open_block().cost, s.stored_cost())
        };
        feed(&mut t, 400);
        while t.scrollback.frozen_blocks().is_empty() || t.scrollback.open_block().cost < 256 << 10 {
            feed(&mut t, 1);
        }
        let had = t.scrollback.stored_cost();
        assert!(had > STILL_MIN_COST && had < share / 4, "fixture: {had} bytes of history");
        assert!(t.scrollback.open_block().cost > had / 8, "fixture: a smaller budget would cut the open block");
        let before = whole(&t);
        t.stop_growing(true);
        assert_eq!(whole(&t), before, "nothing goes when it begins");
        t.stop_growing(true);
        t.set_content_budget(share / 2);
        assert_eq!((t.scrollback.max_cost(), whole(&t)), (had, before), "a new share gives it no more, and takes nothing");
        feed(&mut t, 4000);
        // The block that was open at first could go on; those behind it are of its size.
        assert!(t.scrollback.stored_cost() <= had + had / 8 + 8192, "it grew to {} from {had}", t.scrollback.stored_cost());
        assert!(t.scrollback.rows_dropped() > before.0, "the oldest goes as new comes");
        t.set_content_budget(32 << 10);
        assert_eq!(t.scrollback.max_cost(), 16 << 10, "a smaller share holds");
        t.set_content_budget(share);
        t.stop_growing(false);
        assert_eq!(t.scrollback.max_cost(), share / 2, "and with memory again it has its share");
        feed(&mut t, 4000);
        assert!(t.scrollback.stored_cost() > had + OPEN_BLOCK_MAX_COST);

        let mut new = tile();
        new.stop_growing(true);
        assert_eq!(new.scrollback.max_cost(), STILL_MIN_COST, "one that has just begun");
        assert_eq!(new.media.max_pixels(), 0, "and has no images gets none");
    }

    #[test]
    fn a_tile_whose_program_is_gone_runs_nothing() {
        // `exit` begins as a command in the transcript, and its shell is gone
        // before it can end it.
        use crate::chrome::Fate;
        use beacon::wire::{self, Op};
        let mut t = tile();
        assert!(!t.running(), "nothing began");
        let mut out = Vec::new();
        wire::open(&mut out, Op::Zone, &[("k", "output")]);
        wire::point(&mut out, Op::Mark, &[("k", "cmd"), ("text", "exit")]);
        t.scrollback.feed(&out);
        assert!(t.running(), "a live shell runs it");
        for fate in [Fate::Ended(0), Fate::Ended(3), Fate::Disconnected, Fate::Crashed] {
            t.fate = fate;
            assert!(t.scrollback.running(), "premise: the transcript has no end of it");
            assert!(!t.running(), "{:?}: no program is left to run it", fate);
        }
    }

    #[test]
    fn a_celldiff_clearing_the_top_flag_finalizes_the_held_fragment() {
        // A soft-wrapped row scrolls off (held as a fragment); the producer's
        // CellDiffs say row 0 continues it (still held, joined live); then
        // row 0 restarts -- the flag clears and the fragment lands as a line
        // of its own, never glued to whatever scrolls off next.
        let mut t = tile();
        let row: Vec<Cell> = "abcdefgh".chars().map(cell).collect();
        t.apply(scrolled(&t, vec![true], vec![row]));
        assert!(t.scrollback.open_block().items.is_empty(), "held");
        t.apply(Record::CellDiff {
            changed: vec![(0, 0, cell('i')), (0, 1, cell('j'))],
            cursor: (0, 2, true),
            wrapped: vec![false; 4],
            top_continues: true,
        });
        assert!(t.scrollback.open_block().items.is_empty(), "still held while row 0 continues it");
        assert!(t.grid.top_continues());
        t.apply(Record::CellDiff {
            changed: vec![(0, 0, cell('z'))],
            cursor: (0, 1, true),
            wrapped: vec![false; 4],
            top_continues: false,
        });
        assert!(!t.grid.top_continues());
        let items = &t.scrollback.open_block().items;
        assert_eq!(items.len(), 1, "the fragment is a line now");
        match &items[0] {
            crate::transcript::Item::Line(l) => {
                assert_eq!(l.cells.iter().map(|c| c.ch).collect::<String>(), "abcdefgh")
            }
            _ => panic!("a line"),
        }
    }

    #[test]
    fn a_held_fragment_rides_out_a_tui_session_and_rejoins_its_row_at_leave() {
        // The alt screen's CellDiffs carry a clear flag (no history there)
        // but the main screen comes back whole: the fragment held at entry
        // is still held at leave, and the restored main's flag joins it.
        let mut t = tile();
        let row: Vec<Cell> = "abcdefghABCDEFGHabcd".chars().map(cell).collect();
        t.apply(scrolled(&t, vec![true], vec![row]));
        t.apply(Record::CellDiff {
            changed: vec![(0, 0, cell('i'))],
            cursor: (0, 1, true),
            wrapped: vec![false; 4],
            top_continues: true,
        });
        t.apply(Record::Mode(ScreenMode::AltScreen));
        t.apply(Record::CellDiff {
            changed: vec![(0, 0, cell('T'))],
            cursor: (0, 1, true),
            wrapped: vec![false; 4],
            top_continues: false,
        });
        assert!(t.scrollback.open_block().items.is_empty(), "held through the TUI");
        t.apply(Record::Mode(ScreenMode::Normal));
        t.apply(Record::CellDiff {
            changed: vec![(0, 0, cell('i'))],
            cursor: (0, 1, true),
            wrapped: vec![false; 4],
            top_continues: true,
        });
        assert!(t.scrollback.open_block().items.is_empty(), "still held: row 0 continues it");
        assert!(t.grid.top_continues());
        let (lb, prov) = t.scrollback.live_block(t.grid.cells(), 20, 1, &[false], &t.spans, true);
        match &lb.items[0] {
            crate::transcript::Item::Line(l) => {
                assert_eq!(l.cells.iter().map(|c| c.ch).collect::<String>(), "abcdefghABCDEFGHabcdi")
            }
            _ => panic!("a line"),
        }
        assert_eq!(prov[0].2, 20, "row 0 sits after the twenty held cells");
    }

    #[test]
    fn celldiff_lands_on_the_grid_not_the_scrollback() {
        let mut t = tile();
        t.apply(Record::CellDiff {
            changed: vec![(0, 0, cell('h')), (0, 1, cell('i'))],
            cursor: (0, 2, true),
            wrapped: vec![],
            top_continues: false,
        });
        assert_eq!(t.grid.row(0)[0].ch, 'h');
        assert_eq!(t.grid.row(0)[1].ch, 'i');
        assert_eq!(t.grid.cursor(), (0, 2, true));
        // the grid is not history: the scrollback's open block stays empty.
        assert!(t.scrollback.open_block().items.is_empty());
    }

    #[test]
    fn scrolloff_appends_rows_to_the_scrollback_as_lines() {
        let mut t = tile();
        t.apply(scrolled(&t, vec![false, false], vec![vec![cell('a'), cell('b')], vec![cell('c')]]));
        let items = &t.scrollback.open_block().items;
        assert_eq!(items.len(), 2, "two scrolled rows -> two Line items");
        let line_txt = |it: &Item| -> Vec<char> {
            match it {
                Item::Line(l) => l.cells.iter().map(|c| c.ch).collect(),
                _ => Vec::new(),
            }
        };
        assert_eq!(line_txt(&items[0]), vec!['a', 'b']);
        assert_eq!(line_txt(&items[1]), vec!['c']);
    }

    #[test]
    fn mode_flip_is_recorded() {
        let mut t = tile();
        assert_eq!(t.mode, ScreenMode::Normal);
        t.apply(Record::Mode(ScreenMode::AltScreen));
        assert_eq!(t.mode, ScreenMode::AltScreen);
        t.apply(Record::Mode(ScreenMode::Normal));
        assert_eq!(t.mode, ScreenMode::Normal);
    }

    #[test]
    fn control_records_latch_title_exit_bell() {
        let mut t = tile();
        assert_eq!(t.title, "");
        assert_eq!(t.exited(), None);
        assert!(!t.take_bell());

        t.apply(Record::Control(Control::Title(String::from(
            "edit - foo.rs",
        ))));
        assert_eq!(t.title, "edit - foo.rs");

        t.apply(Record::Control(Control::Bell));
        assert!(t.take_bell(), "bell latched");
        assert!(!t.take_bell(), "bell cleared after one take");

        t.apply(Record::Control(Control::WinsizeAck)); // arms the resize's settle, nothing else
        assert_eq!(t.exited(), None);

        t.apply(Record::Control(Control::Exit(0)));
        assert_eq!(t.exited(), Some(0));
    }

    // BEACON.md 12.11 on the tile path: the cwd report crosses the wire raw
    // and the transcript's one decoder applies it -- a good report sets the
    // directory, a foreign host's or a malformed one changes nothing, and
    // the grid is untouched either way.
    #[test]
    fn a_raw_cwd_report_sets_the_scrollback_directory_through_the_one_decoder() {
        let mut t = tile();
        assert_eq!(t.scrollback.cwd(), "");
        t.apply(Record::Control(Control::Osc7Raw(
            b"file://localhost/lib/aurora".to_vec(),
        )));
        assert_eq!(t.scrollback.cwd(), "/lib/aurora");
        t.apply(Record::Control(Control::Osc7Raw(b"file:///a%20b".to_vec())));
        assert_eq!(t.scrollback.cwd(), "/a b", "percent-decoded, an empty host is ours");
        t.apply(Record::Control(Control::Osc7Raw(
            b"file://otherhost/elsewhere".to_vec(),
        )));
        assert_eq!(t.scrollback.cwd(), "/a b", "another host's report is not ours");
        t.apply(Record::Control(Control::Osc7Raw(b"file://localhost/no\x01ctl".to_vec())));
        assert_eq!(t.scrollback.cwd(), "/a b", "a control byte: rejected");
        t.apply(Record::Control(Control::Osc7Raw(b"garbage".to_vec())));
        assert_eq!(t.scrollback.cwd(), "/a b", "not a file URL: dropped whole");
        assert!(
            t.grid.cells().iter().all(|c| c.ch == ' ' || c.ch == '\0'),
            "the report wrote no cell"
        );
    }

    // BEACON.md 12.12: `mark k=prog` names the tile like an OSC title does;
    // the two channels share one `title`, latest wins in record order; an
    // empty or oversize name is dropped whole.
    #[test]
    fn a_prog_mark_names_the_tile_and_an_osc_title_after_it_wins() {
        let mut t = tile();
        let mut f: Vec<u8> = Vec::new();
        beacon::wire::point(&mut f, beacon::wire::Op::Mark, &[("k", "prog"), ("text", "ut")]);
        t.apply(Record::Control(Control::Osc1936Raw {
            serial: 1,
            frame: f.clone(),
        }));
        assert_eq!(t.title, "ut");
        t.apply(Record::Control(Control::Title(String::from("nora"))));
        assert_eq!(t.title, "nora", "a program's OSC title after the mark wins");
        t.apply(Record::Control(Control::Osc1936Raw { serial: 2, frame: f }));
        assert_eq!(t.title, "ut", "the shell re-asserts at its next prompt");
        let mut e: Vec<u8> = Vec::new();
        beacon::wire::point(&mut e, beacon::wire::Op::Mark, &[("k", "prog"), ("text", "  ")]);
        t.apply(Record::Control(Control::Osc1936Raw { serial: 3, frame: e }));
        assert_eq!(t.title, "ut", "an empty name is dropped whole");
        let long = alloc::string::String::from_utf8(alloc::vec![b'x'; 300]).unwrap();
        let mut l: Vec<u8> = Vec::new();
        beacon::wire::point(&mut l, beacon::wire::Op::Mark, &[("k", "prog"), ("text", &long)]);
        t.apply(Record::Control(Control::Osc1936Raw { serial: 4, frame: l }));
        assert_eq!(t.title, "ut", "an oversize name is dropped whole");
    }

    #[test]
    fn beacon_frame_drives_the_scrollback_zone_cut_not_the_grid() {
        let mut t = tile();
        // an output zone with a cmd mark: the console path's own grammar. This
        // exercises the dispatch (Osc1936Raw -> scrollback.feed), reusing the
        // audited beacon parser; last_command is the observable effect.
        t.apply(Record::Control(Control::Osc1936Raw {
            serial: 0,
            frame: b"\x1b]1936;v1;zone;k=output\x1b\\".to_vec(),
        }));
        t.apply(Record::Control(Control::Osc1936Raw {
            serial: 0,
            frame: b"\x1b]1936;v1;mark;k=cmd;text=ls -l\x1b\\".to_vec(),
        }));
        assert_eq!(t.scrollback.last_command(), Some("ls -l"));
        // the grid is untouched by a control frame.
        assert_eq!(t.grid.row(0)[0].ch, ' ');
    }

    #[test]
    fn resize_reshapes_the_grid() {
        let mut t = tile();
        assert_eq!(t.grid.dims(), (20, 4));
        t.resize(40, 10);
        assert_eq!(t.grid.dims(), (40, 10));
    }

    #[test]
    fn a_line_lands_with_its_own_zone_whichever_is_open() {
        // Lines leave the screen long after they were written: the first zone's
        // third line goes when the second zone is open, and an empty line, which
        // no zone wrote, stays between the lines it stood between.
        let mut t = tile();
        let cut = |t: &mut Tile, serial: u32, k: &str| {
            let frame = alloc::format!("\x1b]1936;v1;zone;k={k}\x1b\\").into_bytes();
            t.apply(Record::Control(Control::Osc1936Raw { serial, frame }));
            t.scrollback.open_block().id
        };
        let say = |t: &mut Tile, lines: &[(char, u32)]| {
            let rows = lines.iter().map(|&(ch, span)| vec![Cell { span, ..cell(ch) }]).collect();
            t.apply(scrolled(&t, vec![false; lines.len()], rows))
        };
        let lines = |t: &Tile, id: u64| -> Vec<String> {
            let b = t.scrollback.block_by_id(id).expect("a block");
            let text = |l: &crate::transcript::Line| l.cells.iter().map(|c| c.ch).collect();
            b.items.iter().map(|it| if let Item::Line(l) = it { text(l) } else { panic!("not a line") }).collect()
        };
        let first = cut(&mut t, 1, "output");
        say(&mut t, &[('1', 1), ('2', 1)]);
        let second = cut(&mut t, 2, "prompt");
        assert_ne!(first, second, "premise");
        say(&mut t, &[('3', 1), (' ', 0), ('4', 1)]);
        assert_eq!(t.scrollback.open_block().items.len(), 0);
        say(&mut t, &[(' ', 0), ('5', 2), (' ', 0), ('6', 2)]);
        assert_eq!(lines(&t, first), ["1", "2", "3", "", "4", ""]);
        assert_eq!(lines(&t, second), ["5", "", "6"]);
    }

    // The render (14.11.3): a Cartoon is composed with a real GlyphSource. These
    // are shape assertions (a Clear, then glyph runs, plus the height contract),
    // not pixel checks -- the pixels are the ls-gfx-session E2E's job.
    fn daylight_tile(cols: usize, rows: usize) -> Tile {
        Tile::new(cols, rows, libhalcyon::theme::daylight_palette())
    }

    #[test]
    fn render_alt_is_grid_only_and_emits_glyphs() {
        let mut gs = GlyphSource::new_vendored(512);
        let sheet = crate::layout::daylight_sheet(100);
        let (cw, ch, _) = gs.mono_cell();
        let mut t = daylight_tile(20, 4);
        t.apply(Record::Mode(ScreenMode::AltScreen));
        t.apply(Record::CellDiff {
            changed: vec![(0, 0, cell('h')), (0, 1, cell('i'))],
            cursor: (0, 2, true),
            wrapped: vec![],
            top_continues: false,
        });
        let mut cart = Cartoon::new();
        let (w, h) = ((20 * cw) as usize, (4 * ch) as usize);
        let content = t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0);
        assert_eq!(content, 4 * ch, "alt-screen content height == grid height");
        assert!(matches!(cart.ops.first(), Some(Op::Clear { .. })));
        assert!(
            cart.ops.iter().any(|o| matches!(o, Op::Glyphs { .. })),
            "the grid's glyphs are emitted"
        );
    }

    #[test]
    fn render_normal_scrollback_adds_height_above_the_grid() {
        let mut gs = GlyphSource::new_vendored(512);
        let sheet = crate::layout::daylight_sheet(100);
        let (cw, ch, _) = gs.mono_cell();
        let mut t = daylight_tile(20, 4);
        t.apply(Record::CellDiff {
            changed: vec![(3, 0, cell('x'))],
            cursor: (3, 1, true),
            wrapped: vec![],
            top_continues: false,
        });
        let mut cart = Cartoon::new();
        let (w, h) = ((20 * cw) as usize, (4 * ch) as usize);
        let grid_only = t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0);
        // Three lines scroll off -> the scrollback grows -> the content is taller
        // than the grid tail alone (the flow renders above it, 14.11.3).
        t.apply(scrolled(&t, vec![false, false, false], vec![vec![cell('a')], vec![cell('b')], vec![cell('c')]]));
        assert_eq!(t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0), grid_only, "three of its rows have moved, and x is under them");
        t.apply(unchanged(&t));
        let with_hist = t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0);
        assert!(
            with_hist > grid_only,
            "scrollback adds content height above the grid tail ({with_hist} > {grid_only})"
        );
    }

    /// DECTCEM survives the whole seam: a child's `ESC[?25l` reaches
    /// `paints_caret`, and `ESC[?25h` brings the caret back.
    ///
    /// Every link is real here -- the vt parses the escape, kaua-term's
    /// Producer diffs it, the record is SERIALIZED AND PARSED BACK (the one
    /// link with two independent sides, so a one-sided change to the cursor
    /// byte fails here rather than in a guest), the Grid stores it and the
    /// predicate the painter asks reads it. Written because a measurement that
    /// claimed this chain was broken turned out to be an observation carried
    /// over from a build that did not emit the escape: a screenshot only says
    /// what it showed when it was TAKEN, and the caret blinks, so no single
    /// frame can settle the question. This can, on every run, in milliseconds.
    #[test]
    fn dectcem_travels_the_whole_seam_to_the_caret_predicate() {
        let mut v = vt::Vt::new(20, 4);
        v.set_capture_events(true);
        let mut p = kaua_term::Producer::new(&v);
        let pal = libhalcyon::theme::daylight_palette();
        let mut t = Tile::new(20, 4, pal);

        // The chain, with the wire in the middle: feed bytes, ship every record
        // through encode/parse, apply. Returns whether a record was produced at
        // all -- a visibility-only change must produce one, or nothing the tile
        // holds could ever learn of it.
        let step = |t: &mut Tile, p: &mut kaua_term::Producer, v: &mut vt::Vt, bytes: &[u8]| {
            let mut out = Vec::new();
            p.feed(v, bytes, &mut out);
            let produced = !out.is_empty();
            for rec in out {
                let mut buf = Vec::new();
                kaua_term::wire::encode_record(&rec, &mut buf);
                // tag, u32 length, payload -- the frame `encode_record` writes.
                let back = kaua_term::wire::parse_record(buf[0], &buf[5..])
                    .expect("the producer's own record must parse");
                assert_eq!(back, rec, "the wire round-trip is lossless");
                t.apply(back);
            }
            produced
        };

        assert!(t.paints_caret(true), "a fresh tile paints a caret");

        // The hide, with NOTHING else in the chunk: no cell changes, so the
        // record exists only because the cursor tuple moved.
        assert!(
            step(&mut t, &mut p, &mut v, b"\x1b[?25l"),
            "a visibility-only change must still emit a record"
        );
        assert!(!v.cursor_visible, "the vt took the DEC-private 25");
        assert!(
            !t.paints_caret(true),
            "the hidden caret reaches the predicate"
        );
        assert!(!t.paints_caret(false), "under either profile");

        // What lantern writes next: its clear and a slide. The caret stays down
        // across a repaint -- the escape is not consumed by the cells that follow.
        step(&mut t, &mut p, &mut v, b"\x1b[0m\x1b[H\x1b[2Jslide one");
        assert_eq!(t.grid.row(0)[0].ch, 's', "the slide landed");
        assert!(!t.paints_caret(true), "and the caret is still down");

        // SGR 25 is blink-off, NOT show-cursor: the `?` is what carries the
        // DEC-private meaning, so the bare form must leave the caret hidden.
        step(&mut t, &mut p, &mut v, b"\x1b[25m");
        assert!(!t.paints_caret(true), "SGR 25 is not DECTCEM");

        // And the way out, which lantern writes on every exit path.
        step(&mut t, &mut p, &mut v, b"\x1b[?25h");
        assert!(t.paints_caret(true), "the show brings the caret back");
    }

    /// HALCYON 14.13: after a whole-screen erase the live tail starts where
    /// a fresh tile's does, with the history above it; the next ScrollOff
    /// hands the view back to the bottom-anchored flow.
    #[test]
    fn a_screen_erase_pins_the_live_tail_to_the_top_of_the_view() {
        let mut gs = GlyphSource::new_vendored(512);
        let sheet = crate::layout::daylight_sheet(100);
        let (cw, ch, _) = gs.mono_cell();
        let (w, h) = ((20 * cw) as usize, (6 * ch) as usize);
        let mut t = daylight_tile(20, 6);
        // History far taller than the view, then a one-line tail.
        let rows: Vec<Vec<Cell>> = (0..30u8)
            .map(|i| vec![cell(char::from(b'a' + i % 26))])
            .collect();
        t.apply(scrolled(&t, vec![false; rows.len()], rows));
        t.apply(Record::CellDiff {
            changed: vec![(0, 0, cell('s'))],
            cursor: (0, 1, true),
            wrapped: vec![],
            top_continues: false,
        });
        let tail_y = |t: &Tile| {
            t.live_laid
                .as_ref()
                .map(|l| l.2)
                .expect("a normal render caches the tail")
        };
        let mut cart = Cartoon::new();
        t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0);
        let flowing = tail_y(&t);
        assert!(
            flowing > sheet.pad_top,
            "premise: unpinned, the history pushes the tail down the view ({flowing})"
        );

        t.apply(Record::Control(Control::ScreenErased));
        let content = t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0);
        assert_eq!(
            tail_y(&t),
            sheet.pad_top,
            "pinned: the tail starts where a fresh tile's does"
        );
        assert!(
            t.frame
                .iter()
                .filter(|&&(id, _, _)| id != GRID_KEY)
                .all(|&(_, y, bh)| y + bh <= 0),
            "and no history shows above it: {:?}",
            t.frame
        );
        assert!(
            content > h as i32,
            "the history is still there, above the view"
        );
        let mut up = i32::MAX;
        t.render(&mut cart, w, h, &mut gs, &sheet, &mut up);
        assert_eq!(
            up,
            content - h as i32,
            "and all of it is reachable by scrolling up"
        );

        t.apply(scrolled(&t, vec![false], vec![vec![cell('z')]]));
        t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0);
        assert_eq!(tail_y(&t), sheet.pad_top, "until the repaint the page stands");
        t.apply(unchanged(&t));
        t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0);
        assert_eq!(
            tail_y(&t),
            flowing,
            "released: the tail is back where the flow puts it"
        );
    }

    /// On the Instrument sheet (28 px of top padding at 100 %): a pinned view
    /// shows none of a short history, and the floor alone overflows the view,
    /// so the position lane is reserved -- there is history to scroll to.
    #[test]
    fn a_pinned_instrument_view_hides_a_short_history_and_reserves_the_lane() {
        let mut gs = GlyphSource::new_vendored(512);
        let s = inst_sheet();
        let (cw, ch, _) = gs.mono_cell();
        let (w, h) = ((60 * cw) as usize, (30 * ch) as usize);
        let mut t = history_tile(60, 30, 64);
        push_history(&mut t, 2, 1, 'h');
        t.apply(Record::CellDiff {
            changed: vec![(0, 0, cell('s'))],
            cursor: (0, 1, true),
            wrapped: vec![],
            top_continues: false,
        });
        let mut cart = Cartoon::new();
        let content = t.render(&mut cart, w, h, &mut gs, &s, &mut 0);
        assert!(content < h as i32 && !t.lane, "premise: it fits unpinned");
        t.apply(Record::Control(Control::ScreenErased));
        let mut cart = Cartoon::new();
        let content = t.render(&mut cart, w, h, &mut gs, &s, &mut 0);
        assert!(content > h as i32, "the floor overflows the view");
        assert!(t.lane, "so the lane is reserved");
        assert_eq!(
            t.live_laid.as_ref().map(|l| l.2),
            Some(s.pad_top),
            "the tail under the Instrument padding"
        );
        assert!(
            t.frame
                .iter()
                .filter(|&&(id, _, _)| id != GRID_KEY)
                .all(|&(_, y, bh)| y + bh <= 0),
            "no history above the tail: {:?}",
            t.frame
        );
    }

    /// A pinned tail taller than the view flows as any tall tail does: its
    /// end, then the bottom padding, meet the view's bottom edge.
    #[test]
    fn a_pinned_tail_taller_than_the_view_still_ends_at_its_bottom() {
        let mut gs = GlyphSource::new_vendored(512);
        let sheet = crate::layout::daylight_sheet(100);
        let (cw, ch, _) = gs.mono_cell();
        let (w, h) = ((20 * cw) as usize, (6 * ch) as usize);
        let mut t = history_tile(20, 20, 64);
        push_history(&mut t, 4, 1, 'h');
        t.apply(Record::CellDiff {
            changed: (0..20u16).map(|r| (r, 0, cell('t'))).collect(),
            cursor: (19, 1, true),
            wrapped: vec![],
            top_continues: false,
        });
        t.apply(Record::Control(Control::ScreenErased));
        let mut cart = Cartoon::new();
        t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0);
        let (tail_h, tail_y) = t
            .live_laid
            .as_ref()
            .map(|l| (l.0.height, l.2))
            .expect("a normal render caches the tail");
        assert!(
            tail_h > h as i32,
            "premise: the tail is taller than the view"
        );
        assert_eq!(
            tail_y + tail_h + sheet.pad_bottom,
            h as i32,
            "the tail's end sits on the view's bottom edge"
        );
    }

    /// Pinned with no history there is nothing to scroll to: the tile lays
    /// out exactly as it did before the clear.
    #[test]
    fn a_pinned_tile_without_history_lays_out_as_a_fresh_one() {
        let mut gs = GlyphSource::new_vendored(512);
        let s = inst_sheet();
        let (cw, ch, _) = gs.mono_cell();
        let (w, h) = ((60 * cw) as usize, (30 * ch) as usize);
        let mut t = history_tile(60, 30, 64);
        t.apply(Record::CellDiff {
            changed: vec![(0, 0, cell('s'))],
            cursor: (0, 1, true),
            wrapped: vec![],
            top_continues: false,
        });
        let mut cart = Cartoon::new();
        let fresh = t.render(&mut cart, w, h, &mut gs, &s, &mut 0);
        let fresh_y = t.live_laid.as_ref().map(|l| l.2);
        t.apply(Record::Control(Control::ScreenErased));
        let mut cart = Cartoon::new();
        let pinned = t.render(&mut cart, w, h, &mut gs, &s, &mut 0);
        assert_eq!(
            (pinned, t.live_laid.as_ref().map(|l| l.2), t.lane),
            (fresh, fresh_y, false),
            "nothing to scroll to, so nothing moves"
        );
    }

    /// Escape in a cleared tile whose view was taken far up: the caret comes to the view, and
    /// the last line is one key away, on the page of its own that the clear made.
    #[test]
    fn a_readers_caret_drags_the_view_to_a_pinned_tail() {
        let mut gs = GlyphSource::new_vendored(512);
        let sheet = crate::layout::daylight_sheet(100);
        let (cw, ch, _) = gs.mono_cell();
        let (w, h) = ((20 * cw) as usize, (12 * ch) as usize);
        let mut t = history_tile(20, 4, 1000);
        push_history(&mut t, 40, 3, 'm');
        t.apply(Record::CellDiff {
            changed: vec![(0, 0, cell('s'))],
            cursor: (0, 1, true),
            wrapped: vec![],
            top_continues: false,
        });
        t.apply(Record::Control(Control::ScreenErased));
        let mut cart = Cartoon::new();
        let mut su = i32::MAX;
        t.render(&mut cart, w, h, &mut gs, &sheet, &mut su);
        assert!(su > 0, "premise: scrolled up into the history");
        let there = su;
        t.inspect();
        t.render(&mut cart, w, h, &mut gs, &sheet, &mut su);
        assert_eq!(su, there, "the view stays");
        assert!(t.insp().unwrap().caret().0 < t.insp().unwrap().history_rows(), "the caret comes");
        press(&mut t, "G", &sheet, &mut gs);
        t.render(&mut cart, w, h, &mut gs, &sheet, &mut su);
        assert!(su < there, "{su} of {there}");
        let caret = filled(&cart, mode_fill(DisplayMode::Normal, &sheet));
        assert!(matches!(caret[..], [(_, y, _, lh)] if y >= 0 && y + lh <= h as i32), "in view: {caret:?} of {h}");
        let (key, y, _) = *view(&t).frame.last().unwrap();
        assert!(key == GRID_KEY && caret[0].1 >= y, "on the tail");
    }

    /// What a selection covers is seen, whatever its rows' own ground: on that ground is its
    /// colour, the text is on it, and no other row has changed.
    #[test]
    fn a_selection_shows_on_the_ground_of_every_row() {
        use libhalcyon::instrument::{Bundle, Profile};
        let inst = crate::layout::sheet_for(&Bundle::builtin(Profile::Instrument), 100, 1280);
        for sheet in [inst, crate::layout::daylight_sheet(100)] {
            let bg = sheet.theme.terminal.bg;
            let text = |s: &str, span: u32| -> Vec<Cell> { s.chars().map(|c| Cell { span, bg, ..cell(c) }).collect() };
            for kind in ["raw", "frozen", "pre", "prose", "grid"] {
                let mut gs = GlyphSource::new_vendored(512);
                let mut t = Tile::new(40, 4, sheet.theme.terminal);
                t.apply(osc(1, "zone;k=output"));
                let within = match kind {
                    "pre" => Some(("pre", "/pre")),
                    "prose" => Some(("em;class=dim", "/em")),
                    _ => None,
                };
                if let Some((open, close)) = within {
                    t.apply(osc(2, open));
                    t.apply(osc(3, close));
                }
                let last = if within.is_some() { 2 } else { 1 };
                if kind == "grid" {
                    let row = text("a row", 1).into_iter().enumerate().map(|(c, cell)| (1, c as u16, cell));
                    t.apply(Record::CellDiff { changed: row.collect(), cursor: (3, 0, false), wrapped: vec![], top_continues: false });
                } else {
                    let rows: Vec<_> = (0..3).map(|_| text("a row", last)).collect();
                    t.apply(scrolled(&t, vec![false; rows.len()], rows));
                }
                if kind == "frozen" {
                    t.apply(osc(4, "/zone"));
                    t.apply(osc(5, "zone;k=output"));
                }
                assert_eq!(t.scrollback.frozen_blocks().iter().any(|b| !b.items.is_empty()), kind == "frozen", "premise ({kind})");
                let (w, h) = (600usize, 300usize);
                let mut draw = |t: &mut Tile| {
                    let (mut cart, mut px) = (Cartoon::new(), vec![0u32; w * h]);
                    t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0);
                    cartoon::execute(&cart, &gs.packer.store, &cart.blobs, &mut px, w, None);
                    (px, cart)
                };
                let what = alloc::format!("{kind} under {:?}", sheet.flow);
                let (plain, _) = draw(&mut t);
                t.inspect();
                let Reader { i, still, .. } = &mut **t.reader.as_mut().unwrap();
                let row = if kind == "grid" { i.history_rows() + 1 } else { 0 };
                assert_eq!(i.text(&still.scrollback, (row, 0), (row, 99)), "a row", "premise ({what})");
                i.select(&still.scrollback, (row, 0), (row, 0), Unit::Line);
                let (px, cart) = draw(&mut t);
                let ink = mode_fill(DisplayMode::Visual, &sheet);
                let (x, y, bw, lh) = *filled(&cart, ink).iter().max_by_key(|r| r.2 * r.3).unwrap_or_else(|| panic!("no selection ({what})"));
                let area = || (y..y + lh).flat_map(move |y| (x..x + bw).map(move |x| y as usize * w + x as usize));
                let of_it = area().filter(|&p| px[p] == ink).count();
                assert!((area().count() / 3..area().count()).contains(&of_it), "{of_it} of {} ({what})", area().count());
                assert!(area().all(|p| plain[p] != ink), "premise: another ground without it ({what})");
                let (from, end) = (y as usize * w, (y + lh) as usize * w);
                assert!(px[..from] == plain[..from] && px[end..] == plain[end..], "that row alone ({what})");
            }
        }
    }

    #[test]
    fn the_pin_is_the_normal_screens_and_only_a_scrolloff_releases_it() {
        let mut t = tile();
        t.apply(Record::Mode(ScreenMode::AltScreen));
        t.apply(Record::Control(Control::ScreenErased));
        assert!(!t.pinned, "an erase claimed on the alt screen pins nothing");
        t.apply(Record::Mode(ScreenMode::Normal));
        t.apply(Record::Control(Control::ScreenErased));
        assert!(t.pinned, "a normal-screen erase pins");
        // `clear`, then an editor, then back: the pin belongs to the screen
        // the editor left alone.
        t.apply(Record::Mode(ScreenMode::AltScreen));
        t.apply(Record::CellDiff {
            changed: vec![(0, 0, cell('e'))],
            cursor: (0, 1, true),
            wrapped: vec![],
            top_continues: false,
        });
        t.apply(Record::Mode(ScreenMode::Normal));
        assert!(t.pinned, "an alt-screen excursion leaves it");
        t.apply(Record::Control(Control::Bell));
        t.apply(Record::CellDiff {
            changed: vec![(1, 0, cell('x'))],
            cursor: (1, 1, true),
            wrapped: vec![],
            top_continues: false,
        });
        assert!(t.pinned, "cells and other controls leave it");
        t.apply(scrolled(&t, vec![false], vec![vec![cell('x')]]));
        assert!(t.pinned, "the page stands until the repaint");
        t.apply(unchanged(&t));
        assert!(!t.pinned, "a ScrollOff releases it");
    }

    /// TC-1 across every link, in the operator's shape: output that has
    /// partly scrolled, the command that starts the deck, then its clear.
    // One chunk of program output through the whole seam: the vt, the
    // producer, the wire both ways, the tile.
    fn seam_step(t: &mut Tile, p: &mut kaua_term::Producer, v: &mut vt::Vt, bytes: &[u8]) {
        let mut out = Vec::new();
        p.feed(v, bytes, &mut out);
        for rec in out {
            let mut buf = Vec::new();
            kaua_term::wire::encode_record(&rec, &mut buf);
            let back = kaua_term::wire::parse_record(buf[0], &buf[5..])
                .expect("the producer's own record must parse");
            assert_eq!(back, rec, "the wire round-trip is lossless");
            t.apply(back);
        }
    }

    /// 9.4: a theme is picked while a program prints. What its terminal says before
    /// it has heard of the theme looks as if it had heard at once, on the screen and
    /// in the history, at every moment.
    #[test]
    fn a_row_of_the_old_theme_does_not_stay_in_the_history() {
        let day = libhalcyon::theme::daylight_palette();
        let picks = [vt::BONFIRE, day, vt::PARCHMENT];
        // `heard`: after which of the program's words the host has the picks up to here.
        let seen = |heard: &[(usize, usize)]| {
            let mut v = vt::Vt::with_palette(20, 4, day);
            v.set_capture_events(true);
            let mut p = kaua_term::Producer::new(&v);
            let mut t = Tile::new(20, 4, day);
            seam_step(&mut t, &mut p, &mut v, b"one\r\n\x1b[31mtwo\x1b[m\r\nthree\r\n");
            let mut moments = Vec::new();
            for (n, pal) in picks.into_iter().enumerate() {
                t.set_palette(if n == 0 { day } else { picks[n - 1] }, pal);
                for word in 0..12 {
                    if let Some(&(_, upto)) = heard.iter().find(|h| h.0 == n * 12 + word) {
                        v.set_palette(picks[upto]);
                        let mut out = Vec::new();
                        p.reemit(&v, &mut |x| out.extend(kaua_term::records(x)));
                        out.into_iter().for_each(|rec| t.apply(rec));
                    }
                    let said = std::format!("\x1b[{}m{n}.{word}\x1b[m \x1b[48;2;1;2;3m.\x1b[m\r\n", 30 + word);
                    seam_step(&mut t, &mut p, &mut v, said.as_bytes());
                    let mut all = Vec::new();
                    for b in t.scrollback.frozen_blocks().iter().chain([t.scrollback.open_block()]) {
                        for it in b.items.iter() {
                            let Item::Line(l) = it else { continue };
                            let ink = |s: u16| (b.styles[s as usize].fg, b.styles[s as usize].bg);
                            all.push(l.cells.iter().map(|c| (c.ch, ink(c.style))).collect::<Vec<_>>());
                        }
                    }
                    for r in 0..t.grid.dims().1 {
                        all.push(t.grid.row(r).iter().map(|c| (c.ch, (c.fg, c.bg))).collect());
                    }
                    moments.push(all);
                }
            }
            moments
        };
        let at_once = seen(&[(0, 0), (12, 1), (24, 2)]);
        assert!(at_once.len() == 36 && at_once[35].len() > 36, "{}", at_once[35].len());
        for heard in [&[(5, 0), (17, 1), (35, 2)][..], &[(20, 1), (30, 2)], &[(14, 0), (28, 2)], &[(33, 2)]] {
            let late = seen(heard);
            for (n, (all, late)) in at_once.iter().zip(&late).enumerate() {
                assert_eq!(all.len(), late.len());
                for (l, (a, b)) in all.iter().zip(late).enumerate() {
                    assert_eq!(a, b, "word {n}, line {l}, heard {heard:?}");
                }
            }
        }
    }

    /// 9.4: a line of which half has left the screen when a theme is picked is of
    /// one ink when it lands, whenever the terminal hears of the theme.
    #[test]
    fn half_a_line_is_not_left_in_the_old_theme() {
        let (old, new) = (vt::BONFIRE, vt::PARCHMENT);
        let has = |p: &vt::Palette, c: u32| c == p.fg || c == p.bg || p.ansi.contains(&c);
        for at_once in [true, false] {
            let mut v = vt::Vt::with_palette(20, 4, old);
            v.set_capture_events(true);
            let mut p = kaua_term::Producer::new(&v);
            let mut t = Tile::new(20, 4, old);
            let said = String::from("one\r\ntwo\r\n\x1b[31m") + &"word ".repeat(20);
            seam_step(&mut t, &mut p, &mut v, said.as_bytes());
            t.set_palette(old, new);
            let hear = |t: &mut Tile, p: &mut kaua_term::Producer, v: &mut vt::Vt| {
                v.set_palette(new);
                let mut out = Vec::new();
                p.reemit(v, &mut |x| out.extend(kaua_term::records(x)));
                out.into_iter().for_each(|rec| t.apply(rec));
            };
            if at_once {
                hear(&mut t, &mut p, &mut v);
            }
            seam_step(&mut t, &mut p, &mut v, b"end\x1b[m\r\n1\r\n2\r\n3\r\n4\r\n");
            if !at_once {
                hear(&mut t, &mut p, &mut v);
            }
            let b = t.scrollback.open_block();
            let line = b.items.iter().find_map(|i| match i {
                Item::Line(l) if l.cells.len() > 100 => Some(l),
                _ => None,
            });
            let line = line.expect("premise: the long line is one line of the history");
            for (n, c) in line.cells.iter().enumerate() {
                let st = &b.styles[c.style as usize];
                assert_eq!((st.fg, st.bg), (new.ansi[1], new.bg), "heard at once {at_once}: letter {n}");
                assert!(!has(&old, st.fg) && !has(&old, st.bg), "premise: the themes share no colour here");
            }
        }
    }

    /// What `said` comes to in the output zone of a tile, on the screen and once
    /// it has left it: the items, a table by its columns' spec and its rows.
    fn shown_and_kept(said: &str) -> [Vec<String>; 2] {
        let mut v = vt::Vt::with_palette(40, 6, libhalcyon::theme::daylight_palette());
        v.set_capture_events(true);
        let mut p = kaua_term::Producer::new(&v);
        let mut t = daylight_tile(40, 6);
        let text = |cells: &[crate::transcript::TCell]| cells.iter().map(|c| c.ch).collect::<String>();
        let say = |b: &Block| -> Vec<String> {
            let item = |i: &Item| match i {
                Item::Line(l) => text(&l.cells),
                Item::Table(t) => {
                    let row = |r: &Vec<Vec<crate::transcript::TCell>>| r.iter().map(|c| text(c)).collect::<Vec<_>>().join("|");
                    let rows: Vec<String> = t.rows.iter().map(row).collect();
                    alloc::format!("{}: {}", core::str::from_utf8(&t.cols).unwrap(), rows.join(" / "))
                }
                Item::Pre(ls) => ls.iter().map(|l| text(&l.cells)).collect::<Vec<_>>().join(" / "),
                _ => String::from("another item"),
            };
            b.items.iter().map(item).collect()
        };
        seam_step(&mut t, &mut p, &mut v, said.as_bytes());
        assert_eq!(t.scrollback.rows_left(), 0, "premise: all of it is on the screen");
        let mut live = say(&t.live_block().0);
        live.truncate(live.iter().rposition(|l| !l.is_empty()).map_or(0, |i| i + 1));
        seam_step(&mut t, &mut p, &mut v, "z\r\n".repeat(6).as_bytes());
        let mut kept = say(t.scrollback.open_block());
        kept.truncate(live.len());
        [live, kept]
    }

    /// A table whose rows are given by their cells, as the two writers of tables
    /// write one: what is between two cells is outside both.
    fn table_said(cols: &str, rows: &[&[&str]]) -> String {
        let z = |b: &str| alloc::format!("\x1b]1936;v1;{b}\x1b\\");
        let row = |r: &&[&str]| {
            let cells: Vec<String> = r.iter().map(|c| z("cell") + c + &z("/cell")).collect();
            z("row") + &cells.join("  ") + &z("/row") + "\r\n"
        };
        z(&alloc::format!("table;cols={cols}")) + &rows.iter().map(row).collect::<String>() + &z("/table")
    }

    /// A line with a table's row may hold other text: a program that ended its
    /// own without a line break ran before the table's. Nothing of it is lost,
    /// and blanks alone are no text.
    #[test]
    fn the_text_beside_a_tables_row_is_not_lost() {
        let z = |b: &str| alloc::format!("\x1b]1936;v1;{b}\x1b\\");
        let table = table_said("lr", &[&["a", "1"], &["b", "2"]]);
        let first = |by: &str| table.replacen("\r\n", by, 1);
        for (what, said, want) in [
            ("a table alone", table.clone(), &["lr: a|1 / b|2"][..]),
            ("text before it", String::from("total: ") + &table, &["total: a  1", "lr: b|2"]),
            ("blanks before it", String::from("  ") + &table, &["lr: a|1 / b|2"]),
            ("text behind a row", first(" <- this\r\n"), &["a  1 <- this", "lr: b|2"]),
            ("blanks behind a row", first("   \r\n"), &["lr: a|1 / b|2"]),
            ("text between two cells", table.replacen("  ", " | ", 1), &["a | 1", "lr: b|2"]),
            ("the end of a `pre` before it", z("pre") + "x\r\ny " + &z("/pre") + &table, &["x / y a  1", "lr: b|2"]),
        ] {
            let [live, kept] = shown_and_kept(&(z("zone;k=output") + &said));
            assert_eq!(live, want, "{what}: on the screen");
            assert_eq!(kept, want, "{what}: in the history");
        }
        // Text that no frame came before has no tag at all.
        let [live, kept] = shown_and_kept(&(String::from("total: ") + &z("zone;k=output") + &table));
        assert_eq!((&live, &kept), (&vec![String::from("total: a  1"), String::from("lr: b|2")], &live), "text without a tag");
    }

    /// A cell without text leaves nothing on the screen but its place: the
    /// cells behind it are in their own columns.
    #[test]
    fn a_cell_without_text_keeps_its_column() {
        let wide: Vec<String> = (0..18).map(|i| alloc::format!("{i}")).collect();
        let wide: Vec<&str> = wide.iter().map(|s| if s == "3" { "" } else { s.as_str() }).collect();
        for (what, rows, want) in [
            ("in the middle", &[&["a", "", "c"][..], &["d", "e", "f"]][..], "lll: a||c / d|e|f"),
            ("at the front", &[&["", "b", "c"], &["d", "e", "f"]], "lll: |b|c / d|e|f"),
            ("two of them", &[&["", "", "c"], &["d", "e", "f"]], "lll: ||c / d|e|f"),
            ("at the end", &[&["a", "b", ""], &["d", "e", "f"]], "lll: a|b / d|e|f"),
            ("more columns than a tag can count", &[&wide], "lll: 0|1|2||4|5|6|7|8|9|10|11|12|13|14|15|16|17"),
        ] {
            let [live, kept] = shown_and_kept(&(String::from("\x1b]1936;v1;zone;k=output\x1b\\") + &table_said("lll", rows)));
            assert_eq!(live, [want], "{what}: on the screen");
            assert_eq!(kept, [want], "{what}: in the history");
        }
    }

    fn history_lines(t: &Tile) -> Vec<String> {
        t.scrollback
            .open_block()
            .items
            .iter()
            .filter_map(|it| match it {
                Item::Line(l) => Some(l.cells.iter().map(|c| c.ch).collect()),
                _ => None,
            })
            .collect()
    }

    /// The vt reports the erase, the producer orders it, the record crosses
    /// the wire, and the tile keeps the erased screen as history and pins.
    #[test]
    fn a_clear_crosses_the_whole_seam_keeping_the_erased_screen_as_history() {
        let mut v = vt::Vt::new(20, 4);
        v.set_capture_events(true);
        let mut p = kaua_term::Producer::new(&v);
        let mut t = Tile::new(20, 4, libhalcyon::theme::daylight_palette());
        // Four rows: 1..3 scroll off; 4..6 and the command line are the
        // screen, and the newline that runs the command scrolls 4 off too.
        seam_step(
            &mut t,
            &mut p,
            &mut v,
            b"1\r\n2\r\n3\r\n4\r\n5\r\n6\r\n% lantern deck",
        );
        seam_step(&mut t, &mut p, &mut v, b"\r\n\x1b[0m\x1b[H\x1b[2Jslide one");
        assert_eq!(
            history_lines(&t),
            ["1", "2", "3", "4", "5", "6", "% lantern deck"],
            "nothing the program erased is lost, the command that ran it included"
        );
        assert!(t.pinned, "and the view is pinned");
        assert_eq!(t.grid.row(0)[0].ch, 's', "the slide is the live screen");
    }

    /// ut's redraw after `clear`: its prompt at the top-left, then `\r ESC[J`
    /// from the block's top on every keystroke. None of it is a clear.
    #[test]
    fn typing_after_a_clear_files_no_keystroke_into_the_history() {
        let mut v = vt::Vt::new(20, 4);
        v.set_capture_events(true);
        let mut p = kaua_term::Producer::new(&v);
        let mut t = Tile::new(20, 4, libhalcyon::theme::daylight_palette());
        seam_step(&mut t, &mut p, &mut v, b"% clear\r\n\x1b[H\x1b[2J\x1b[3J% ");
        assert_eq!(
            history_lines(&t),
            ["% clear"],
            "premise: the clear kept the screen"
        );
        for typed in ["% l", "% la", "% lan"] {
            seam_step(
                &mut t,
                &mut p,
                &mut v,
                alloc::format!("\r\x1b[J{typed}").as_bytes(),
            );
        }
        assert_eq!(
            history_lines(&t),
            ["% clear"],
            "no keystroke reached the history"
        );
        assert!(t.pinned, "and the view stays pinned");
    }

    /// What ut writes round a command in a tile of 20 columns: the line, what
    /// the command said in its zone, a row's width of blanks, the exit, and the
    /// next prompt, which erases from the row that it begins on.
    fn seam_command(line: &str, said: &str) -> String {
        let z = |b: &str| alloc::format!("\x1b]1936;v1;{b}\x1b\\");
        alloc::format!(
            "{line}\r\n{}{}{said}\x1b[m\x1b[?7h{}\r{}{}{}\r\x1b[J$ ",
            z("/zone"),
            z("zone;k=output"),
            " ".repeat(20),
            z("mark;k=exit;code=0"),
            z("/zone"),
            z("zone;k=prompt"),
        )
    }

    /// A command's last line without a line break is a line of its output, with
    /// nothing glued to it; one with a line break, a command that says nothing
    /// and one that clears the screen leave no line behind that they did not
    /// write.
    #[test]
    fn a_last_line_without_a_line_break_is_a_line_of_the_output() {
        let long = "12345678901234567890ab";
        for (said, want) in [
            ("one", vec!["one"]),
            ("one\r\ntwo", vec!["one", "two"]),
            ("one\r\n", vec!["one"]),
            ("", vec![]),
            ("\x1b[H\x1b[2J\x1b[3J", vec![]),
            ("\x1b[H\x1b[2J\x1b[3Jone", vec!["one"]),
            (long, vec![long]),
            (&long[..20], vec![&long[..20]]),
            // The report of a job behind the last line, as ut writes it: on a row
            // of its own, without the blanks and without an empty row.
            ("one\x1b[m\x1b[?7h                    \r\x1b[J[1]+ Done\r\n", vec!["one", "[1]+ Done"]),
            ("one\r\n\x1b[m\x1b[?7h                    \r\x1b[J[1]+ Done\r\n", vec!["one", "[1]+ Done"]),
        ] {
            // From the top of the screen, and from its last row.
            for above in ["", "a\r\nb\r\nc\r\n"] {
                let mut v = vt::Vt::new(20, 4);
                v.set_capture_events(true);
                let mut p = kaua_term::Producer::new(&v);
                let mut t = Tile::new(20, 4, libhalcyon::theme::daylight_palette());
                seam_step(&mut t, &mut p, &mut v, above.as_bytes());
                seam_step(&mut t, &mut p, &mut v, b"\x1b]1936;v1;zone;k=prompt\x1b\\\r\x1b[J$ ");
                seam_step(&mut t, &mut p, &mut v, seam_command("cat f", said).as_bytes());
                // Four commands that say nothing scroll all of it into the history.
                for _ in 0..4 {
                    seam_step(&mut t, &mut p, &mut v, seam_command(":", "").as_bytes());
                }
                // Every line of the history in its order, whichever block is
                // open when its row leaves the screen, blanks and all.
                let sb = &t.scrollback;
                let lines: Vec<String> = sb
                    .frozen_blocks()
                    .iter()
                    .chain(core::iter::once(sb.open_block()))
                    .flat_map(|b| b.items.iter())
                    .map(|it| match it {
                        Item::Line(l) => l.cells.iter().map(|c| c.ch).collect(),
                        _ => String::from("not a line"),
                    })
                    .collect();
                let at = lines
                    .iter()
                    .position(|l| l == "$ cat f")
                    .unwrap_or_else(|| panic!("no prompt in {lines:?}"));
                let rest = &lines[at + 1..];
                let (out, after) = rest.split_at(want.len().min(rest.len()));
                assert_eq!(out, want, "after {said:?} below {above:?}: {lines:?}");
                assert!(!after.is_empty() && after.iter().all(|l| l == "$ :"), "{lines:?}");
            }
        }
    }

    /// A fragment that scrolled off stops being continued when row 0 restarts;
    /// the next rows to leave, in the same chunk, must not glue to it.
    #[test]
    fn a_restarted_top_row_never_glues_to_the_fragment_above() {
        let mut v = vt::Vt::new(4, 2);
        v.set_capture_events(true);
        let mut p = kaua_term::Producer::new(&v);
        let mut t = Tile::new(4, 2, libhalcyon::theme::daylight_palette());
        seam_step(&mut t, &mut p, &mut v, b"abcdefghij\x1b[HXY\x1b[2J");
        assert_eq!(history_lines(&t), ["abcd", "XYgh", "ij"]);
    }

    /// A reset (RIS) rescues a tile a crashed TUI left on the alt screen: the
    /// tile returns to the normal screen, the main screen's text moves to
    /// history, and the view pins like any clear.
    #[test]
    fn a_reset_rescues_a_tile_left_on_the_alt_screen() {
        let mut v = vt::Vt::new(20, 4);
        v.set_capture_events(true);
        let mut p = kaua_term::Producer::new(&v);
        let mut t = Tile::new(20, 4, libhalcyon::theme::daylight_palette());
        seam_step(&mut t, &mut p, &mut v, b"% top\r\n\x1b[?1049hcrashed");
        assert_eq!(
            t.mode,
            ScreenMode::AltScreen,
            "premise: the tile shows the alt screen"
        );
        seam_step(&mut t, &mut p, &mut v, b"\x1bc");
        assert_eq!(
            t.mode,
            ScreenMode::Normal,
            "the reset returned the tile to the normal screen"
        );
        assert_eq!(
            history_lines(&t),
            ["% top"],
            "the main screen's text moved to history"
        );
        assert!(t.pinned, "and the view is pinned");
        assert!(
            t.grid.row(0).iter().all(|c| c.ch == ' '),
            "the live screen is blank"
        );
    }

    /// A line whose head scrolled off before a TUI took the alt screen stays
    /// one line when a reset, not the TUI's own leave, brings the main screen
    /// back and moves it into history.
    #[test]
    fn a_reset_on_the_alt_screen_keeps_a_held_line_whole() {
        let mut v = vt::Vt::new(4, 3);
        v.set_capture_events(true);
        let mut p = kaua_term::Producer::new(&v);
        let mut t = Tile::new(4, 3, libhalcyon::theme::daylight_palette());
        seam_step(&mut t, &mut p, &mut v, b"abcdefghijklm");
        seam_step(&mut t, &mut p, &mut v, b"\x1b[?1049hTUI");
        seam_step(&mut t, &mut p, &mut v, b"\x1bc");
        assert_eq!(history_lines(&t), ["abcdefghijklm"]);
    }

    /// In a one-row tile each row that leaves by autowrap is continued by the
    /// next one on row 0: the line lands whole.
    #[test]
    fn a_one_row_tile_keeps_an_autowrapped_line_whole() {
        let mut v = vt::Vt::new(4, 1);
        v.set_capture_events(true);
        let mut p = kaua_term::Producer::new(&v);
        let mut t = Tile::new(4, 1, libhalcyon::theme::daylight_palette());
        seam_step(&mut t, &mut p, &mut v, b"abcdefghij\r\n");
        assert_eq!(history_lines(&t), ["abcdefghij"]);
    }

    /// A restart that leaves the screen as the producer last sent it still
    /// ends the line above: the next line to leave does not glue to it.
    #[test]
    fn a_restart_that_changes_nothing_else_still_ends_the_line_above() {
        let mut v = vt::Vt::new(4, 2);
        v.set_capture_events(true);
        let mut p = kaua_term::Producer::new(&v);
        let mut t = Tile::new(4, 2, libhalcyon::theme::daylight_palette());
        seam_step(&mut t, &mut p, &mut v, b"abcde\r\n\x1b[H\x1b[1JXYZ\r\n\r\n");
        assert_eq!(history_lines(&t), ["abcd", "XYZ"]);
    }

    /// A clear moves row 0 into history before it reports the restart, so a
    /// line whose head scrolled off earlier lands whole -- ED 2, ED 3 and a
    /// reset alike.
    #[test]
    fn a_clear_keeps_the_line_row_zero_continues() {
        for clear in [&b"\x1b[2J"[..], b"\x1b[3J", b"\x1bc"] {
            let mut v = vt::Vt::new(4, 2);
            v.set_capture_events(true);
            let mut p = kaua_term::Producer::new(&v);
            let mut t = Tile::new(4, 2, libhalcyon::theme::daylight_palette());
            seam_step(&mut t, &mut p, &mut v, b"abcdef\r\n");
            seam_step(&mut t, &mut p, &mut v, clear);
            assert_eq!(history_lines(&t), ["abcdef"], "{clear:?}");
            assert!(t.pinned, "{clear:?}");
        }
    }

    #[test]
    fn render_normal_tail_is_proportional_with_a_caret() {
        // PL-4b: the normal-mode tail renders PROPORTIONAL (via live_block, not
        // the mono paint_grid); a 2px ember caret marks the grid cursor; and a
        // mostly-blank TALL grid TRIMS -- the content height is far below
        // rows*cell_h.
        let mut gs = GlyphSource::new_vendored(512);
        let sheet = crate::layout::daylight_sheet(100);
        let (_, ch, _) = gs.mono_cell();
        let mut t = daylight_tile(20, 24); // tall grid, one line of content
        t.apply(Record::CellDiff {
            changed: vec![(0, 0, cell('h')), (0, 1, cell('i'))],
            cursor: (0, 2, true),
            wrapped: vec![],
            top_continues: false,
        });
        let mut cart = Cartoon::new();
        let (w, h) = (20 * 8, (24 * ch) as usize);
        let content = t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0);
        assert!(
            content < 24 * ch,
            "the trimmed proportional tail is far below the full mono grid ({content} < {})",
            24 * ch
        );
        let caret = cart.ops.iter().any(|op| {
            matches!(op, Op::Rect { w: 2, color, .. } if *color == DAYLIGHT.ember)
        });
        assert!(caret, "a 2px ember caret beam is painted at the grid cursor");
    }

    /// A tile whose scrollback freezes a block every `lines` rows (zone cuts)
    /// and holds at most `max_blocks` frozen blocks.
    fn history_tile(cols: usize, rows: usize, max_blocks: usize) -> Tile {
        Tile {
            grid: Grid::new(cols, rows, libhalcyon::theme::daylight_palette().fg, libhalcyon::theme::daylight_palette().bg),
            scrollback: {
                let mut t = Transcript::with_caps(
                    libhalcyon::theme::daylight_palette(),
                    max_blocks,
                    DEFAULT_MAX_COST,
                    DEFAULT_MAX_LINES_PER_BLOCK,
                );
                t.set_cells_mode(true);
                t
            },
            inks: Inks::new(libhalcyon::theme::daylight_palette()),
            media: crate::inlinecache::InlineCache::new(DEFAULT_MAX_COST / 2),
            allowance: 2 * DEFAULT_MAX_COST,
            stopped: None,
            mode: ScreenMode::Normal,
            title: String::new(),
            fate: crate::chrome::Fate::Live,
            caret_on: true,
            exit: None,
            bell: false,
            pinned: false,
            rows_came: false,
            page: vt::FrameHold::default(),
            whole: false,
            resize_acked: false,
            screen_pending: false,
            heights: VecDeque::new(),
            shed: 0,
            held: None,
            heights_width: 0,
            frame: Vec::new(),
            spans: SpanMap::new(),
            laid_last: 0,
            laid_lines_last: 0,
            laid_items_last: 0,
            walked_last: 0,
            live_laid: None,
            painted: Painted::default(),
            painted_grid: PaintedGrid::default(),
            lane: false,
            lane_passes: 0,
            reader: None,
            query: String::new(),
            mouse: Mouse::default(),
            key_here: HeldKey::default(),
            size: (0, 0),
            hold: vt::FrameHold::default(),
        }
    }

    /// `blocks` zones whose lines have left the screen before the next one
    /// opens, each cell written under the frame that opened its zone.
    fn push_history(t: &mut Tile, blocks: usize, lines_per_block: usize, ch: char) {
        for _ in 0..blocks {
            let open = t.scrollback.open_block().id;
            let c = Cell { span: open as u32, ..cell(ch) };
            let rows: Vec<Vec<Cell>> = (0..lines_per_block).map(|_| vec![c; 3]).collect();
            t.apply(scrolled(&t, vec![false; rows.len()], rows));
            t.apply(unchanged(t));
            // a zone cut freezes the open block and opens the next one
            t.apply(Record::Control(Control::Osc1936Raw {
                serial: open as u32 + 1,
                frame: b"\x1b]1936;v1;zone;k=output\x1b\\".to_vec(),
            }));
            assert_eq!(t.scrollback.open_block().id, open + 1, "premise");
        }
    }

    #[test]
    fn a_view_in_the_history_stands_while_more_is_said() {
        let mut gs = GlyphSource::new_vendored(512);
        let sheet = crate::layout::daylight_sheet(100);
        let (cw, ch, _) = gs.mono_cell();
        let (w, h) = ((20 * cw) as usize, (6 * ch) as usize);
        let mut cart = Cartoon::new();
        let mut t = history_tile(20, 4, 60);
        push_history(&mut t, 40, 3, 'm');
        let mut paint = |t: &mut Tile, su: &mut i32| {
            t.render(&mut cart, w, h, &mut gs, &sheet, su);
            let seen = t.frame.iter().find(|f| f.1 + f.2 > 0).unwrap();
            (seen.0, seen.1)
        };
        // At the end the view follows what is said.
        let mut su = 0;
        let end = paint(&mut t, &mut su);
        push_history(&mut t, 2, 3, 'n');
        assert!(paint(&mut t, &mut su).0 > end.0 && su == 0, "the tail is followed");
        // In the middle of a block it does not, wherever the lines land: in
        // new blocks, in the open one, on the screen.
        su = 10 * ch + 3;
        let was = paint(&mut t, &mut su);
        assert!(was.1 < 0, "premise: the view begins inside a block: {was:?}");
        let mut before = su;
        for step in 0..3 {
            match step {
                0 => push_history(&mut t, 3, 3, 'o'),
                1 => t.apply(scrolled(&t, vec![false, false], vec![vec![cell('p')], vec![cell('p')]])),
                _ => t.apply(Record::CellDiff {
                    changed: vec![(0, 0, cell('q')), (3, 0, cell('q'))],
                    cursor: (3, 1, true),
                    wrapped: vec![],
                    top_continues: false,
                }),
            }
            assert_eq!(paint(&mut t, &mut su), was, "step {step}");
            assert!(su > before, "step {step}: premise: something was said below");
            before = su;
        }
        // A step of the wheel beside new lines is that step and no more.
        push_history(&mut t, 1, 3, 'r');
        su += 2;
        assert_eq!(paint(&mut t, &mut su), (was.0, was.1 + 2));
        // With its block gone the view is at the oldest row that is left.
        push_history(&mut t, 80, 3, 's');
        let oldest = t.scrollback.frozen_blocks()[0].id;
        assert!(oldest > was.0, "premise: the block is gone");
        assert_eq!(paint(&mut t, &mut su).0, oldest);
        let top = su;
        su = i32::MAX;
        paint(&mut t, &mut su);
        assert_eq!(su, top, "and no higher than that");
        // Back at the end it follows again.
        su = 0;
        paint(&mut t, &mut su);
        push_history(&mut t, 1, 3, 't');
        paint(&mut t, &mut su);
        assert_eq!(su, 0);
    }

    #[test]
    fn a_view_above_the_first_block_cut_stands_too() {
        // No zone was ever closed: the only block is the open one.
        let mut gs = GlyphSource::new_vendored(512);
        let sheet = crate::layout::daylight_sheet(100);
        let (cw, ch, _) = gs.mono_cell();
        let (w, h) = ((20 * cw) as usize, (4 * ch) as usize);
        let mut cart = Cartoon::new();
        let mut t = history_tile(20, 4, 60);
        let say = |t: &mut Tile, n: usize| {
            t.apply(scrolled(&t, vec![false; n], vec![vec![cell('m')]; n]))
        };
        say(&mut t, 30);
        assert!(t.scrollback.frozen_blocks().is_empty(), "premise");
        let mut su = 5 * ch;
        t.render(&mut cart, w, h, &mut gs, &sheet, &mut su);
        let was = (t.frame[0], su);
        say(&mut t, 7);
        t.render(&mut cart, w, h, &mut gs, &sheet, &mut su);
        assert_eq!(t.frame[0].1, was.0 .1, "the block begins where it did");
        assert!(su > was.1);
    }

    /// The tile's whole flow laid without the cache: every block and the live
    /// tail, under their keys.
    pub(super) fn whole_flow(t: &Tile, w: i32, sheet: &Sheet, gs: &mut GlyphSource) -> Vec<(u64, LaidBlock)> {
        let media = Some(&t.media);
        let live = t.live_block().0;
        let sb = &t.scrollback;
        let blocks: Vec<&Block> = sb.frozen_blocks().iter().chain([sb.open_block()]).collect();
        let badge = |b: &Block| b.failed().filter(|_| live.first_zone.is_none_or(|z| b.id < z));
        // What the evicted blocks left stays with the first that is left.
        let mut from = t.heights.front().map(|at| at.from.clone()).unwrap_or_default();
        let mut out = Vec::new();
        for (i, b) in blocks.iter().enumerate() {
            let next = blocks[i + 1..].iter().map(|n| (*n, badge(n)));
            let next = next.chain((!t.pinned).then_some((&live, None))).filter(|_| badge(b).is_none());
            let lead = Lead::of(b, Lead::rows_behind(next), sheet, gs, media);
            let (laid, to) = lay(b, w, sheet, gs, media, &from, &lead, badge(b), View::ALL, None);
            out.push((if i + 1 == blocks.len() { u64::MAX } else { b.id }, laid));
            from = to;
        }
        if t.pinned {
            from = Edge::default();
        }
        out.push((GRID_KEY, lay(&live, w, sheet, gs, media, &from, &Lead::default(), None, View::ALL, None).0));
        out
    }

    /// The lines of text in view, as the last frame placed its blocks: where
    /// each piece is painted, what its line says, and the column it begins at.
    fn pieces_seen(t: &Tile, (w, h): (usize, usize), sheet: &Sheet, gs: &mut GlyphSource) -> Vec<(i32, String, usize)> {
        let lay_w = w as i32 - if t.lane { crate::indicator::lane(sheet) } else { 0 };
        let live = t.live_block().0;
        let mut out = Vec::new();
        for ((key, laid), &(id, y, tall)) in whole_flow(t, lay_w, sheet, gs).iter().zip(t.frame.iter()) {
            assert_eq!((*key, laid.height), (id, tall), "the cache says what the flow is");
            let b = match id {
                GRID_KEY => &live,
                u64::MAX => t.scrollback.open_block(),
                _ => t.scrollback.block_by_id(id).unwrap(),
            };
            for l in laid.lines.iter().filter(|l| y + l.y + l.h > 0 && y + l.y < h as i32) {
                if let Some(Item::Line(line)) = b.items.get(l.src_item) {
                    out.push((y + l.y, line.cells.iter().map(|c| c.ch).collect(), first_col(l)));
                }
            }
        }
        out
    }

    fn both_profiles() -> [Sheet; 2] {
        let inst = libhalcyon::instrument::Bundle::builtin(libhalcyon::instrument::Profile::Instrument);
        [crate::layout::daylight_sheet(100), crate::layout::sheet_for(&inst, 100, 1280)]
    }

    /// A reader who has scrolled up a little has rows of the live screen in
    /// view. Every line that a program adds moves rows from there into the open
    /// block; each new block has margins of its own. The line at the top of
    /// the view, a long one by its second or third piece, does not move.
    #[test]
    fn the_first_line_of_a_view_stands_while_a_program_speaks() {
        let (w, h) = (264usize, 200usize);
        for (n, sheet) in both_profiles().into_iter().enumerate() {
            let mut gs = GlyphSource::new_vendored(1024);
            let mut cart = Cartoon::new();
            let (mut from_screen, mut from_history, mut in_a_line) = (0, 0, 0);
            for step in 1..=24 {
                let mut v = vt::Vt::new(40, 14);
                v.set_capture_events(true);
                let mut p = kaua_term::Producer::new(&v);
                let mut t = daylight_tile(40, 14);
                let say = |i: i32, k: i32| match (i + k) % 4 {
                    0 => alloc::format!("{i}.{k} {}\r\n", "long ".repeat(18)),
                    _ => alloc::format!("{i}.{k}\r\n"),
                };
                seam_step(&mut t, &mut p, &mut v, b"\x1b]1936;v1;zone;k=prompt\x1b\\$ ");
                for i in 0..14 {
                    let said: String = (0..i % 4).map(|k| say(i, k)).collect();
                    seam_step(&mut t, &mut p, &mut v, seam_command(&alloc::format!("cmd {i}"), &said).as_bytes());
                }
                let last: String = (0..40).map(|k| say(99, k)).collect();
                let last = seam_command("the last", &last);
                let at = last.find("99.0").unwrap();
                seam_step(&mut t, &mut p, &mut v, last[..at].as_bytes());
                let mut su = 0;
                t.render(&mut cart, w, h, &mut gs, &sheet, &mut su);
                su = step * 17;
                t.render(&mut cart, w, h, &mut gs, &sheet, &mut su);
                let first = |t: &Tile, gs: &mut GlyphSource| pieces_seen(t, (w, h), &sheet, gs).swap_remove(0);
                let was = first(&t, &mut gs);
                match t.held.unwrap().at {
                    Place::Row { .. } => from_screen += 1,
                    Place::Line(_) => from_history += 1,
                    Place::Tail { .. } => unreachable!("nobody reads"),
                }
                in_a_line += (was.2 > 0) as i32;
                let before = su;
                for (k, line) in last[at..].split_inclusive('\n').enumerate() {
                    seam_step(&mut t, &mut p, &mut v, line.as_bytes());
                    t.render(&mut cart, w, h, &mut gs, &sheet, &mut su);
                    assert_eq!(first(&t, &mut gs), was, "profile {n}, {step} steps up, line {k}");
                }
                assert!(su > before + 40 * 14, "premise: much was said below");
            }
            assert!(from_screen > 2 && from_history > 2 && in_a_line > 2, "premise: {from_screen} {from_history} {in_a_line}");
        }
    }

    /// What is shown of `t`: itself, or the still copy that a reader has.
    fn view(t: &Tile) -> &Tile {
        t.reader.as_ref().map_or(t, |r| &r.still)
    }

    /// The blocks of a reader's view, each laid whole, where the last frame put it.
    fn laid_view(t: &mut Tile, sheet: &Sheet, gs: &mut GlyphSource) -> Vec<(Part, i32, LaidBlock)> {
        t.in_reader(|i, still| laid_of(i, still, sheet, gs)).expect("a reader")
    }

    fn laid_of(i: &Inspection, still: &Tile, sheet: &Sheet, gs: &mut GlyphSource) -> Vec<(Part, i32, LaidBlock)> {
        let sb = &still.scrollback;
        let lay = |&(key, y, h): &(u64, i32, i32)| {
            let part = i.part_of(sb, key).expect("a part of the view");
            let want = Want { part, block: i.block(sb, part).unwrap(), view: View::ALL, row: None };
            let laid = still.lay_want(want, still.painted.width, sheet, gs);
            assert_eq!(laid.height, h, "the frame says what the view is");
            (part, y, laid)
        };
        still.frame.iter().map(lay).collect()
    }

    /// The lines of a reader's view on the screen: the row of each, its top and its height.
    fn view_lines(t: &mut Tile, sheet: &Sheet, gs: &mut GlyphSource) -> Vec<(usize, i32, i32)> {
        let all = laid_view(t, sheet, gs);
        let Reader { i, still, .. } = &**t.reader.as_ref().unwrap();
        let mut out = Vec::new();
        for (part, y, laid) in &all {
            for n in 0..crate::extent::lines(laid) {
                let (item, sub) = crate::extent::row_on(laid, n);
                if let Some(row) = i.row_of(&still.scrollback, *part, item, sub) {
                    let (ly, lh) = crate::extent::line_box(laid, n, sheet);
                    out.push((row, y + ly, lh));
                }
            }
        }
        out
    }

    /// The top and the height of the line that a reader's caret is on, on the screen.
    fn caret_at(t: &mut Tile, sheet: &Sheet, gs: &mut GlyphSource) -> (i32, i32) {
        t.in_reader(|i, still| {
            let sb = &still.scrollback;
            let key = i.key_of(sb, i.caret_part(sb).unwrap()).unwrap();
            let by = still.frame.iter().find(|f| f.0 == key).unwrap().1;
            let (y, h) = i.caret_line(sb, sheet, gs, |w, gs| still.lay_want(w, still.painted.width, sheet, gs)).expect("a line");
            (by + y, h)
        })
        .expect("a reader")
    }

    /// A search goes on by a slice a pass; as many as it takes.
    fn search_ends(t: &mut Tile) {
        while t.insp().is_some_and(|i| i.searching()) {
            t.search();
        }
    }

    /// A reader's caret on the start of row `row`.
    fn go_row(t: &mut Tile, row: usize) {
        let Reader { i, still, .. } = &mut **t.reader.as_mut().expect("a reader");
        i.go_row(&still.scrollback, row + 1);
    }

    /// The wheel takes the view from `was` to `to` before a frame.
    fn wheel(t: &mut Tile, was: i32, to: i32) {
        if was == 0 {
            t.at_the_end();
        }
        if to != was {
            t.view_moved();
        }
    }

    /// The caret's line is in view, also when it is a picture, in the history and on what
    /// was the live screen: all of it if it fits, the nearer end if it does not, and where
    /// the view was if that is inside it. A selection goes round the pictures in it.
    #[test]
    fn without_the_memory_for_a_still_copy_nothing_is_inspected() {
        let sheet = daylight_sheet(100);
        let mut d = Desk::new(&sheet, 20, 6, (400, 300), b"abc def\r\nghi jkl\r\nmno pqr\r\n");
        let was = d.draw();
        assert!(!crate::short::without_spare(|| d.t.inspect()) && d.t.insp().is_none());
        assert_eq!(d.draw(), was, "nothing has changed");
        // A click still is one, and a drag that would have selected is told.
        let (from, to) = (d.spot('g'), d.spot('q'));
        assert_eq!(crate::short::without_spare(|| d.click(from)), Release::Click(None));
        let drag = |d: &mut Desk| {
            d.now += 1_000 * MS;
            d.t.pointer(from);
            d.down();
            d.go(to);
            d.up()
        };
        assert_eq!(crate::short::without_spare(|| drag(&mut d)), Release::NoMemory);
        assert!(d.t.insp().is_none());
        // With memory again both work.
        assert_eq!(drag(&mut d), Release::Selected);
        d.t.leave_inspection();
        assert!(d.t.inspect() && d.t.insp().is_some());
    }

    /// Else the bytes that were asked for are somebody else's before the copy has them.
    #[test]
    fn a_still_copy_is_made_while_its_room_is_held() {
        let sheet = daylight_sheet(100);
        let d = Desk::new(&sheet, 20, 6, (400, 300), "abc def\r\n".repeat(50).as_bytes());
        let (all, bare) = (crate::short::bare(|| d.t.copied(Rows::default())).1, crate::short::bare(|| d.t.freeze(0).unwrap()).1);
        assert!(all > 5 && bare == 1, "{all} blocks, {bare} of them before there was room: one asks for it");
        // What is asked for is beyond a frame's part.
        let parts = crate::aside::Parts { frame: 1 << 20, reader: 1 << 20 };
        crate::aside::ballast_is(parts);
        let (r, cost) = (d.t.freeze(0).unwrap(), d.t.reader_cost(0));
        assert_eq!(crate::short::laid(), (parts.frame + cost, parts.whole()));
        // With too little for all, a list for the rows that the heap has free is taken off that.
        let rows = d.t.grid.dims().1;
        let list = Inspection::cost_of(&d.t.scrollback, rows) - d.t.scrollback.still_bytes();
        assert!(list > 50 * 12 && r.i.row_count() * 12 <= list, "premise: {list}");
        let least = parts.frame + cost - list;
        let freeze = |room, hole| crate::short::with_room(room, hole, || d.t.freeze(0)).is_some();
        assert_eq!([freeze(least, true), freeze(least - 1, true), freeze(parts.frame + cost - 1, false), freeze(parts.frame + cost, false)],
            [true, false, false, true]);
        let bare = crate::short::bare(|| assert!(freeze(least, true))).1;
        assert_eq!((crate::short::laid(), bare), ((least, parts.whole()), 2), "the list, and one asks for the rest");
    }

    /// What is asked for before a reader begins is twice what that takes, or more, whatever
    /// the history is made of: the other half is for their first keys.
    #[test]
    fn a_reader_takes_no_more_than_was_asked_for() {
        let z = |s: &str| alloc::format!("\x1b]1936;v1;{s}\x1b\\");
        let open = z("zone;k=output");
        let said = [
            ("nothing", String::new()),
            ("lines", String::from("a line of some length\r\n").repeat(3000)),
            ("empty lines", String::from("\r\n").repeat(3000)),
            ("a zone still open", open.clone() + &String::from("0123456789 0123456789\r\n").repeat(200)),
            ("many zones", (z("/zone") + &open + "x\r\n").repeat(600)),
            ("a pre", open.clone() + &z("pre") + &String::from("ab\r\n").repeat(200)),
            ("half a line in colours", (0..150).map(|i| alloc::format!("\x1b[38;2;{i};0;0mx")).collect::<String>().repeat(40)),
            ("a colour for each letter", (0..1900).map(|i| alloc::format!("\x1b[38;2;{};{};0mx", i / 256, i % 256)).collect()),
            ("an object for each letter", open.clone() + &(0..1900).map(|i| z(&alloc::format!("obj;type=path;ref=/{i}")) + "x" + &z("/obj")).collect::<String>()),
            ("a table", open.clone() + &z("table;cols=llllllll") + &(z("row") + &(z("cell") + "x" + &z("/cell") + "  ").repeat(8) + &z("/row") + "\r\n").repeat(22)),
        ];
        let sheet = daylight_sheet(100);
        for (what, bytes) in &said {
            for (cols, rows) in [(80, 24), (20, 4)] {
                let mut d = Desk::new(&sheet, cols, rows, (900, 500), bytes.as_bytes());
                // The marks are the history's to copy, not the reader's.
                let asked = (d.t.reader_cost(d.t.frame.len()) - d.t.scrollback.marks_bytes()) as isize;
                let (r, most, _) = crate::short::peak(|| d.t.copied(Rows::default()));
                assert!(most > 0 && most <= asked / 2, "{what}, {cols}x{rows}: {most} of {asked}");
                d.t.begin(r);
                let (_, frame, _) = crate::short::peak(|| d.draw());
                let (_, most, _) = crate::short::peak(|| d.keys("kkgg"));
                assert!(frame > 0 && most <= frame.max(asked / 2) + asked / 2, "{what}, {cols}x{rows}: keys took {most}, a frame {frame}, of {asked}");
            }
        }
    }

    /// The part of the ballast that is a reader's is enough for a whole display of text, for the colours
    /// that `ls` gives it, and for a history at its cap behind it that is rows of one letter, as `yes` writes them.
    #[test]
    fn a_reader_of_a_whole_display_fits_beyond_the_frame() {
        let sheet = daylight_sheet(100);
        let name = |i| alloc::format!("\x1b[34mdirectory{i:02}\x1b[0m  \x1b[32mprogram{i:02}\x1b[0m  file{i:02}.txt  ");
        let ls = (0..60).map(name).collect::<String>() + "\r\n";
        for (cols, rows, w, h) in [(160, 45, 1280, 800), (240, 62, 1920, 1080), (480, 126, 3840, 2160)] {
            for (what, bytes) in [("text", "0123456789 ".repeat(43 * 126)), ("ls", ls.repeat(130)), ("yes", "y\r\n".repeat(150_000))] {
                // The history is the same on each, and the part the smallest here.
                if what == "yes" && w != 1280 {
                    continue;
                }
                let mut d = Desk::new(&sheet, cols, rows, (w, h - 20), b"");
                d.t.set_content_budget(32 << 20);
                d.print(bytes.as_bytes());
                d.draw();
                assert_eq!(d.t.scrollback.blocks_dropped() > 0, what == "yes", "premise: {what} at the cap");
                let asked = d.t.reader_cost(d.t.frame.len());
                let (_, takes, _) = crate::short::peak(|| d.t.copied(Rows::default()));
                let part = crate::ballast::parts_for(w as u32, h as u32).reader;
                std::eprintln!("COST reader {what} at {w}x{h}: {asked} of {part}, {takes} taken, {} rows gone", d.t.scrollback.rows_dropped());
                assert!(takes > 0 && 2 * takes <= asked as isize && asked <= part, "{what} at {w}x{h}: {asked} asked, {takes} taken, of {part}");
            }
        }
    }

    #[test]
    fn a_picture_is_a_line_that_the_caret_can_stand_on() {
        let lines = |a: usize, b: usize| (a..b).map(|i| alloc::format!("line {i}\r\n")).collect::<String>();
        let (rows, w, h) = (8usize, 264usize, 200usize);
        for (n, sheet) in both_profiles().iter().enumerate() {
            let mut gs = GlyphSource::new_vendored(1024);
            for (ih, behind, from) in [(60, 100, 0), (60, 100, 4000), (900, 100, 0), (900, 100, 9000), (60, 2, 0), (60, 2, 9000), (900, 2, 0), (900, 2, 9000)] {
                let at = alloc::format!("profile {n}, {ih} px high, {behind} lines behind it, from {from}");
                let mut v = vt::Vt::with_palette(40, rows, libhalcyon::theme::daylight_palette());
                v.set_capture_events(true);
                let mut p = kaua_term::Producer::new(&v);
                let mut t = daylight_tile(40, rows);
                assert!(t.place_image(1, 64, ih, vec![0xFF33_6699; (64 * ih) as usize]));
                let picture = alloc::format!("\x1b]1936;v1;obj;type=inline-image;ref={:032x}\x1b\\caption\x1b]1936;v1;/obj\x1b\\\r\n", 1);
                let said = String::from("\x1b]1936;v1;zone;k=prompt\x1b\\$ ") + &seam_command("view", &(lines(0, 60) + &picture + &lines(60, 60 + behind)));
                seam_step(&mut t, &mut p, &mut v, said.as_bytes());
                t.inspect();
                let Reader { i, still, .. } = &**t.reader.as_ref().unwrap();
                let its = |r: &usize| i.text(&still.scrollback, (*r, 0), (*r, 99)).trim() == "caption";
                let row = (0..i.row_count()).find(its).expect("the picture's row");
                assert_eq!(row >= i.history_rows(), behind == 2, "premise: {at}");
                for selected in [false, true] {
                    if selected {
                        let Reader { i, still, .. } = &mut **t.reader.as_mut().unwrap();
                        i.select(&still.scrollback, (row - 2, 0), (row, 0), Unit::Char);
                    } else {
                        go_row(&mut t, row);
                    }
                    let mut su = from;
                    let mut cart = Cartoon::new();
                    t.render(&mut cart, w, h, &mut gs, sheet, &mut su);
                    let picture = |(_, y, laid): &(Part, i32, LaidBlock)| laid.images.first().map(|i| (y + i.y, i.x, laid.image_size(i)));
                    let (y, x, (iw, high)) = laid_view(&mut t, sheet, &mut gs).iter().find_map(picture).expect("the picture");
                    let (high, end) = (high as i32, h as i32);
                    let want = if (from > 0) == (high <= end) { y + high == end } else { y == 0 };
                    let want = want || su == from && y >= 0 && y + high <= end;
                    assert!(want, "{at}: the picture is at {y}, {high} high");
                    let ink = mode_fill(if selected { DisplayMode::Visual } else { DisplayMode::Normal }, sheet);
                    let edge = (x, y, iw as i32, sheet.hairline.max(1));
                    assert_eq!(filled(&cart, ink).iter().filter(|r| **r == edge).count(), 1, "{at}, selected {selected}: its frame");
                    if high > end {
                        let inside = if from > 0 { su - 300 } else { su + 300 };
                        wheel(&mut t, su, inside);
                        su = inside;
                        t.render(&mut cart, w, h, &mut gs, sheet, &mut su);
                        assert_eq!((su, t.insp().unwrap().caret().0), (inside, row), "{at}: the view moves in the picture");
                    }
                }
            }
        }
    }

    /// The budget is a share of the session's heap, so what a history is
    /// charged has to be what it takes, whatever its rows are made of: here a
    /// tile alone, filled until it forgets its first rows. A table of narrow
    /// cells took five times its charge, also when a text that made room for
    /// it was told not to grow.
    #[test]
    fn a_history_takes_no_more_than_it_is_charged() {
        let z = |b: &str| alloc::format!("\x1b]1936;v1;{b}\x1b\\");
        let row = |n: usize, text: &str| z("row") + &(z("cell") + text + &z("/cell") + " ").repeat(n) + &z("/row") + "\r\n";
        let obj = |ty: &str, refv: &str| z(&alloc::format!("obj;type={ty};ref={refv}")) + "x" + &z("/obj");
        let table = z("table;cols=l");
        let shapes = [
            ("lines of twenty letters", String::new(), String::from("twenty letters here.\r\n")),
            ("text, and then a table in little memory", String::new(), String::from("twenty letters here.\r\n")),
            ("lines of two letters", String::new(), String::from("ab\r\n")),
            ("empty lines", String::new(), String::from("\r\n")),
            ("6 cells of six letters", table.clone(), row(6, "abcdef")),
            ("16 cells of two letters", table.clone(), row(16, "ff")),
            ("48 cells of a letter", table.clone(), row(48, "x")),
            ("a table for each row", String::new(), table.clone() + &row(6, "abcdef") + &z("/table")),
            ("a table for each letter", String::new(), table.clone() + &row(1, "x") + &z("/table")),
            ("a pre of short lines", z("pre"), String::from("ab\r\n")),
            ("a pre for each line", String::new(), z("pre") + "ab\r\n" + &z("/pre")),
            ("an aside", z("aside"), String::from("ab\r\n")),
            ("a rule for each line", String::new(), z("rule") + "ab\r\n"),
            ("a colour for each letter", String::new(), (0..90).map(|i| alloc::format!("\x1b[38;2;{i};0;0mx")).collect::<String>() + "\r\n"),
            ("short objects", String::new(), obj("p", "r").repeat(50) + "\r\n"),
            ("paths", String::new(), obj("path", "/usr/lib/x").repeat(50) + "\r\n"),
            ("a zone for each line", String::new(), String::from("ab\r\n") + &z("/zone") + &z("zone;k=output")),
            ("a zone for each line in colours", String::new(), String::from("\x1b[31ma\x1b[32mb\x1b[33mc\x1b[34md\x1b[35me\x1b[m\r\n") + &z("/zone") + &z("zone;k=output")),
            ("a zone for each line behind a rule", String::new(), z("rule") + "ab\r\n" + &z("/zone") + &z("zone;k=output")),
            ("a prompt, a command and its line", String::new(), z("/zone") + &z("zone;k=prompt") + "$ ls\r\n" + &z("/zone") + &z("zone;k=output") + &z("mark;k=cmd;text=ls") + "ab\r\n" + &z("mark;k=exit;code=1")),
            ("zones that say nothing", String::new(), z("mark;k=exit;code=1") + &z("/zone") + &z("zone;k=output")),
        ];
        for (what, first, each) in shapes {
            let (mut t, _, held) = crate::short::peak(|| {
                let mut v = vt::Vt::with_palette(100, 5, libhalcyon::theme::daylight_palette());
                v.set_capture_events(true);
                let mut p = kaua_term::Producer::new(&v);
                let mut t = daylight_tile(100, 5);
                t.set_content_budget(8 << 20);
                seam_step(&mut t, &mut p, &mut v, (z("zone;k=output") + &first).as_bytes());
                let each = each.repeat(40);
                let fits = |t: &Tile| t.scrollback.rows_dropped() == 0 && t.scrollback.frozen_blocks().len() < crate::transcript::DEFAULT_MAX_BLOCKS;
                while fits(&t) && !(what.starts_with("text, ") && t.scrollback.stored_cost() > 7 << 19) {
                    seam_step(&mut t, &mut p, &mut v, each.as_bytes());
                }
                if fits(&t) {
                    t.stop_growing(true);
                    let rows = z("/zone") + &z("zone;k=output") + &table + &row(48, "x").repeat(1500);
                    seam_step(&mut t, &mut p, &mut v, rows.as_bytes());
                    assert!(!fits(&t), "premise: the table takes the text's place");
                }
                t
            });
            let (charged, blocks) = (t.scrollback.stored_cost(), t.scrollback.frozen_blocks().len());
            let full = charged > 3 << 20 || blocks == crate::transcript::DEFAULT_MAX_BLOCKS;
            assert!(full && charged <= t.scrollback.max_cost() + (256 << 10), "premise: {what}: {charged}");
            // Counted from what is in it, a block is what it was charged.
            for b in t.scrollback.frozen_blocks() {
                let (counted, charged) = (b.footprint(), b.cost);
                assert!(counted.abs_diff(charged) <= charged / 8, "{what}: {counted} counted, {charged} charged");
            }
            // What goes with the history was its own. The rest is a tile's that has none, and
            // what that is charged.
            let ((), _, gone) = crate::short::peak(|| t.scrollback.forget(&Default::default()));
            let (history, rest) = ((-gone) as usize, held + gone);
            assert!(history <= charged + charged / 8, "{what}: {history} bytes of the heap for {charged}");
            // The styles of the zone that goes on are charged when it ends.
            let styles = t.scrollback.open_block().styles.capacity() * core::mem::size_of::<crate::transcript::Style>();
            let left = (t.scrollback.stored_cost() + styles) as isize;
            assert!(rest < (256 << 10) + left, "{what}: {rest} beside the history, {left} charged");
        }
    }

    /// A program may go on with one table for as long as it likes. An empty cell
    /// keeps its column in every row of it, in the least history that a tile has.
    #[test]
    fn an_empty_cell_keeps_its_column_in_a_long_table() {
        let z = |b: &str| alloc::format!("\x1b]1936;v1;{b}\x1b\\");
        let cell = |s: &str| z("cell") + s + &z("/cell") + " ";
        let mut v = vt::Vt::with_palette(60, 6, libhalcyon::theme::daylight_palette());
        v.set_capture_events(true);
        let mut p = kaua_term::Producer::new(&v);
        let mut t = daylight_tile(60, 6);
        t.set_content_budget(1 << 20);
        seam_step(&mut t, &mut p, &mut v, (z("zone;k=output") + &z("table;cols=lll;hdr=1")).as_bytes());
        let mut seen = 0;
        for n in 0..6000 {
            let row = z("row") + &cell(&alloc::format!("a{n}")) + &cell("") + &cell("c") + &z("/row") + "\r\n";
            seam_step(&mut t, &mut p, &mut v, row.as_bytes());
            if n % 500 != 499 {
                continue;
            }
            for it in t.scrollback.frozen_blocks().iter().chain([t.scrollback.open_block()]).flat_map(|b| b.items.iter()) {
                let Item::Table(m) = it else { panic!("premise: a table") };
                for r in &m.rows {
                    let lens: Vec<usize> = r.iter().map(Vec::len).collect();
                    assert!(lens.len() == 3 && lens[0] > 1 && lens[1..] == [0, 1], "after {n} rows: {lens:?}");
                    seen += 1;
                }
            }
        }
        assert!(seen > 6000, "premise: {seen}");
    }

    /// A tile with what is higher than its view: a picture, a line, a `pre`, a
    /// table; with empty rows on its screen, behind text and before it, and two
    /// that are not shown. In one zone, or each in one of its own.
    fn tall_things(sheet: &Sheet, zones: bool) -> Tile {
        let z = |b: &str| alloc::format!("\x1b]1936;v1;{b}\x1b\\");
        let lines = |a: usize, b: usize| (a..b).map(|i| alloc::format!("line {i}\r\n")).collect::<String>();
        let picture = |i: u32| z(&alloc::format!("obj;type=inline-image;ref={i:032x}")) + "caption" + &z("/obj") + "\r\n";
        let mut v = vt::Vt::with_palette(40, 8, sheet.theme.terminal);
        v.set_capture_events(true);
        let mut p = kaua_term::Producer::new(&v);
        let mut t = Tile::new(40, 8, sheet.theme.terminal);
        let cell = |i: usize| z("cell") + &alloc::format!("cell {i}") + &z("/cell") + " ";
        let parts = [
            lines(0, 9),
            picture(1),
            picture(2),
            lines(9, 12),
            "a long line ".repeat(90) + "\r\n\r\n",
            picture(3),
            z("pre") + &lines(12, 60) + &z("/pre"),
            z("table;cols=lr") + &(0..40).map(|i| z("row") + &cell(i) + &cell(i * i) + &z("/row") + "\r\n").collect::<String>() + &z("/table"),
            lines(60, 64),
            picture(4),
            String::from("\r\n\r\nend\r\n\r\n\r\n\x1b[2A"),
        ];
        let said = parts.join(&if zones { z("/zone") + &z("zone;k=output") } else { String::new() });
        seam_step(&mut t, &mut p, &mut v, (z("zone;k=prompt") + "$ " + &seam_command("view", &said)).as_bytes());
        for (i, h) in [(1, 900), (2, 700), (3, 60), (4, 900)] {
            assert!(t.place_image(i, 64, h, vec![0xFF33_6699; 64 * h as usize]));
        }
        t
    }

    /// A tile with pictures as high as its view, a pixel less and a pixel more:
    /// under one another, and under one to three lines.
    fn view_high_things(sheet: &Sheet, zones: bool, h: usize) -> Tile {
        let z = |b: &str| alloc::format!("\x1b]1936;v1;{b}\x1b\\");
        let mut v = vt::Vt::with_palette(40, 8, sheet.theme.terminal);
        v.set_capture_events(true);
        let mut p = kaua_term::Producer::new(&v);
        let mut t = Tile::new(40, 8, sheet.theme.terminal);
        let part = |i: usize| (0..i % 4).map(|k| alloc::format!("line {i}.{k}\r\n")).collect::<String>()
            + &z(&alloc::format!("obj;type=inline-image;ref={:032x}", i % 3 + 1)) + "caption" + &z("/obj") + "\r\n";
        let said = (0..36).map(part).collect::<Vec<_>>().join(&if zones { z("/zone") + &z("zone;k=output") } else { String::new() });
        seam_step(&mut t, &mut p, &mut v, (z("zone;k=prompt") + "$ " + &seam_command("view", &(said + "end\r\n"))).as_bytes());
        for i in 1..=3 {
            let tall = h as u32 + i - 2;
            assert!(t.place_image(i as u128, 64, tall, vec![0xFF33_6699; 64 * tall as usize]));
        }
        t
    }

    /// The wheel shows a reader all there is, up and down: the view goes on by a step at each
    /// notch, and every line and picture is in it. The caret goes along, and stays where it is
    /// for as long as that shows.
    #[test]
    fn the_wheel_goes_over_nothing_under_a_reader() {
        for (n, sheet) in both_profiles().iter().flat_map(|s| [s, s]).enumerate() {
            let zones = n % 2 == 1;
            let mut t = tall_things(sheet, zones);
            assert_eq!(t.scrollback.frozen_blocks().len() > 7, zones, "premise: each in a block of its own");
            for [notches, stayed] in wheel_all_over(&mut t, sheet, 200, &alloc::format!("profile {n}")) {
                assert!(notches > 60 && stayed > notches / 4 && stayed < notches - 10, "{notches} {stayed}");
            }
        }
    }

    /// The same in a tile that is little higher than the wheel's step, or as high.
    #[test]
    fn the_wheel_goes_over_nothing_in_a_low_tile() {
        for (n, sheet) in both_profiles().iter().flat_map(|s| [s, s]).enumerate() {
            let step = 3 * GlyphSource::new_vendored(1024).mono_cell().1 as usize;
            for h in [step, step + 1, step + 7, step + 18] {
                let mut t = view_high_things(sheet, n % 2 == 1, h);
                assert_eq!(t.scrollback.frozen_blocks().len() > 30, n % 2 == 1, "premise: each in a block of its own");
                for [notches, _] in wheel_all_over(&mut t, sheet, h, &alloc::format!("profile {n}, view {h}")) {
                    assert!(notches > 60, "premise: {notches}");
                }
            }
        }
    }

    /// A line that has partly left the screen, higher than the view: all of it.
    #[test]
    fn the_wheel_goes_over_no_part_of_a_line_that_is_leaving_the_screen() {
        for (n, sheet) in both_profiles().iter().enumerate() {
            let mut v = vt::Vt::with_palette(40, 8, sheet.theme.terminal);
            v.set_capture_events(true);
            let mut p = kaua_term::Producer::new(&v);
            let mut t = Tile::new(40, 8, sheet.theme.terminal);
            let said = (0..150).map(|i| alloc::format!("line {i}\r\n")).collect::<String>() + &"a long line ".repeat(150);
            seam_step(&mut t, &mut p, &mut v, seam_command("say", &said).as_bytes());
            assert!(t.grid.top_continues(), "premise: the line began before the screen's first row");
            let mut gs = GlyphSource::new_vendored(1024);
            t.render(&mut Cartoon::new(), 264, 200, &mut gs, sheet, &mut 0);
            let (live, prov) = t.live_block();
            let laid = layout_block(&live, t.painted.width, sheet, &mut gs);
            let tall: i32 = laid.lines.iter().filter(|l| l.src_item == prov[0].0).map(|l| l.h).sum();
            assert!(tall > 400, "the first row has the line's beginning: {tall}");
            wheel_all_over(&mut t, sheet, 200, &alloc::format!("profile {n}"));
        }
    }

    /// A tile as the session drives it: what is said, the wheel, a frame.
    struct Seat {
        t: Tile,
        v: vt::Vt,
        p: kaua_term::Producer,
        su: i32,
    }

    impl Seat {
        fn new(cols: usize, rows: usize, sheet: &Sheet) -> Seat {
            let mut v = vt::Vt::with_palette(cols, rows, sheet.theme.terminal);
            v.set_capture_events(true);
            let p = kaua_term::Producer::new(&v);
            Seat { t: Tile::new(cols, rows, sheet.theme.terminal), v, p, su: 0 }
        }

        fn hears(&mut self, said: &str) {
            seam_step(&mut self.t, &mut self.p, &mut self.v, said.as_bytes());
        }

        fn is_cut(&mut self, cols: usize, rows: usize) {
            self.t.resize(cols, rows);
            for rec in seam_resized(&mut self.p, &mut self.v, cols, rows) {
                self.t.apply(rec);
            }
        }

        /// A frame, the wheel having taken the view to `to`. Where the view begins in
        /// the flow, and what is painted.
        fn sees(&mut self, to: i32, (w, h): (usize, usize), gs: &mut GlyphSource, sheet: &Sheet) -> (i32, Vec<u32>) {
            let was = core::mem::replace(&mut self.su, to);
            if to != was {
                wheel(&mut self.t, was, to);
            }
            let mut cart = Cartoon::new();
            let content = self.t.render(&mut cart, w, h, gs, sheet, &mut self.su);
            let mut px = vec![0u32; w * h];
            cartoon::execute(&cart, &gs.packer.store, &cart.blobs, &mut px, w, None);
            (content - self.su - h as i32, px)
        }
    }

    /// What `t` is told by a repaint of its screen after the first `gone` rows have
    /// left it, the last of them going on in the next one if `on`.
    fn moved_up(t: &Tile, gone: usize, on: bool, ink: vt::Palette) -> Record {
        let ((cols, rows), (cr, cc, seen)) = (t.grid.dims(), t.grid.cursor());
        let blank = Cell { ch: ' ', fg: ink.fg, bg: ink.bg, attrs: 0, span: 0 };
        let left = t.grid.cells().iter().skip(gone * cols).copied().chain(core::iter::repeat(blank));
        Record::CellDiff {
            changed: left.take(rows * cols).enumerate().map(|(i, c)| ((i / cols) as u16, (i % cols) as u16, c)).collect(),
            cursor: (cr.saturating_sub(gone) as u16, cc as u16, seen && cr >= gone),
            wrapped: t.grid.wrapped().iter().skip(gone).copied().chain(core::iter::repeat(false)).take(rows).collect(),
            top_continues: if gone > 0 { on } else { t.grid.top_continues() },
        }
    }

    /// Rows leave the screen in one record and the repaint that shows it is another.
    /// Between the two a tile shows what one does whose repaint came with them: each
    /// row once, for the view, the wheel, a click, and one who begins to read there.
    #[test]
    fn a_row_that_has_left_is_shown_once_before_the_repaint_too() {
        let [mut torn, mut bare, mut high, mut hits, mut read] = [0; 5];
        for seed in 1..=6u32 {
            let sheet = &both_profiles()[seed as usize % 2];
            let ink = sheet.theme.terminal;
            let mut gs = GlyphSource::new_vendored(1024);
            let mut rng = seed.wrapping_mul(0x9E37_79B9) | 1;
            let mut next = |k: u32| {
                rng ^= rng << 13;
                rng ^= rng >> 17;
                rng ^= rng << 5;
                (rng >> 7) % k
            };
            let (w, h) = (264usize, [60, 200, 330][next(3) as usize]);
            let step = 3 * gs.mono_cell().1;
            let rows = 3 + next(10) as usize;
            // The second one's screen is repainted at once.
            let mut both = [Seat::new(40, rows, sheet), Seat::new(40, rows, sheet)];
            let first = String::from("\x1b]1936;v1;zone;k=output\x1b\\") + &random_output(&mut next, 1, 40);
            for r in both.iter_mut() {
                r.hears(&first);
                r.sees(0, (w, h), &mut gs, sheet);
            }
            for k in 0..20 {
                let kind = [0, 1, 3][next(3) as usize];
                let many = [1, 3, 12][next(3) as usize];
                let said = match next(12) {
                    // More than one record carries.
                    0 if k % 5 == 0 => (0..360).map(|i| alloc::format!("{k}.{i}\r\n")).collect(),
                    1 => seam_command("it", &random_output(&mut next, kind, many)).replace("code=0", "code=3") + "\x1b]1936;v1;/zone\x1b\\\x1b]1936;v1;zone;k=output\x1b\\",
                    2 => "w".repeat(1 + next(900) as usize),
                    _ => random_output(&mut next, kind, many),
                };
                let mut out = Vec::new();
                let a = &mut both[0];
                a.p.feed(&mut a.v, said.as_bytes(), &mut out);
                let mut gone = 0;
                for (n, rec) in out.into_iter().enumerate() {
                    let [a, b] = &mut both;
                    let left = if let Record::ScrollOff { rows, wrapped } = &rec { Some((rows.len(), wrapped.last() == Some(&true))) } else { None };
                    let repaint = matches!(rec, Record::CellDiff { .. });
                    a.t.apply(rec.clone());
                    if repaint {
                        gone = 0;
                        b.t.apply(moved_up(&a.t, 0, false, ink));
                    } else {
                        b.t.apply(rec);
                    }
                    if let Some((many, on)) = left {
                        gone += many;
                        b.t.apply(moved_up(&a.t, gone, on, ink));
                    } else if next(4) > 0 {
                        continue;
                    }
                    // Nothing is left on it: an empty row, or what half a line goes on in.
                    let none = gone >= a.t.grid.content_rows();
                    let by = step * [0, 0, 1, 2, 5, -1, -2, -9][next(8) as usize];
                    let [one, two] = [a, b].map(|r| r.sees((r.su + by).max(0), (w, h), &mut gs, sheet));
                    let [a, b] = &mut both;
                    let at = alloc::format!("seed {seed}, step {k}, record {n}: {gone} of {rows} rows have left, by {by} to {}, view {h}", a.su);
                    assert_eq!(a.su > 0, b.su > 0, "{at}");
                    assert_eq!(one.0, two.0, "{at}: where the view begins");
                    let differ = (0..h).find(|&y| one.1[y * w..][..w] != two.1[y * w..][..w]);
                    assert_eq!(differ, None, "{at}: row {differ:?} of the view");
                    if gone == 0 {
                        continue;
                    }
                    for _ in 0..6 {
                        let (x, y) = (next(120) as i32, next(h as u32) as i32);
                        let [one, two] = [&mut *a, &mut *b].map(|r| r.t.object_at(x, y, sheet, &mut gs));
                        assert_eq!(one, two, "{at}: a click at {x} {y}");
                        hits += one.is_some() as i32;
                    }
                    let on_it = a.t.grid.cursor().0 >= gone;
                    let begun = [&*a, &*b].map(|r| {
                        let Reader { i, still, .. } = *r.t.freeze(0).unwrap();
                        (i.text(&still.scrollback, (0, 0), (usize::MAX, 0)), i.caret())
                    });
                    assert_eq!(begun[0].0, begun[1].0, "{at}: what a reader has");
                    assert!(!on_it || begun[0].1 == begun[1].1, "{at}: the caret is on {:?} and {:?}", begun[0].1, begun[1].1);
                    torn += 1;
                    bare += none as i32;
                    high += (a.su > 0) as i32;
                    read += on_it as i32;
                }
            }
        }
        assert!(torn > 100 && bare > 10 && high > 30 && hits > 5 && read > 10, "premise: {torn} {bare} {high} {hits} {read}");
    }

    /// The view of one who has scrolled up stands at every record of what a shell and its
    /// programs say.
    #[test]
    fn a_view_stands_between_the_rows_and_the_repaint() {
        let z = |b: &str| alloc::format!("\x1b]1936;v1;{b}\x1b\\");
        let (cols, rows, w, h) = (60usize, 16usize, 480usize, 240usize);
        let lines = |a: usize, b: usize| (a..=b).map(|i| alloc::format!("{i}\r\n")).collect::<String>();
        let begins = |l: &str| alloc::format!("{l}\r\n{}{}{}", z("/zone"), z("zone;k=output"), z("mark;k=cmd;text=it"));
        let ends = || alloc::format!("\x1b[m\x1b[?7h{}\r{}{}{}\r\x1b[J~ > ", " ".repeat(cols), z("mark;k=exit;code=0"), z("/zone"), z("zone;k=prompt"));
        for (n, sheet) in both_profiles().iter().enumerate() {
            let mut gs = GlyphSource::new_vendored(1024);
            let step = 3 * gs.mono_cell().1;
            for (at_once, notches) in [(1usize, 2), (3, 2), (3, 4), (12, 4), (40, 2), (40, 5)] {
                let mut r = Seat::new(cols, rows, sheet);
                r.hears(&(z("zone;k=prompt") + "~ > " + &begins("seq 1 90") + &lines(1, 90) + &ends() + &begins("seq 91 130")));
                r.sees(0, (w, h), &mut gs, sheet);
                let mut top = 0;
                for _ in 0..notches {
                    top = r.sees(r.su + step, (w, h), &mut gs, sheet).0;
                }
                assert!(r.su > 0, "premise");
                let mut left = 0;
                let said: Vec<String> = (91..=130).map(|i| lines(i, i)).collect();
                for piece in said.chunks(at_once).map(|c| c.concat()).chain([ends()]) {
                    let mut out = Vec::new();
                    r.p.feed(&mut r.v, piece.as_bytes(), &mut out);
                    for rec in out {
                        left += matches!(rec, Record::ScrollOff { .. }) as i32;
                        let kind = alloc::format!("{rec:?}").chars().take(20).collect::<String>();
                        r.t.apply(rec);
                        let (now, _) = r.sees(r.su, (w, h), &mut gs, sheet);
                        assert_eq!(now, top, "profile {n}, {at_once} lines at once, {notches} notches up, after {kind}");
                    }
                }
                assert!(left > 0, "premise: {left}");
            }
        }
    }

    /// A size that changes between the two finds each line once as well.
    #[test]
    fn a_new_size_between_the_rows_and_the_repaint_doubles_no_line() {
        let sheet = &both_profiles()[0];
        let mut between = 0;
        for (cols, rows) in [(40usize, 8usize), (40, 12), (40, 5), (30, 8), (52, 8), (30, 5), (52, 12)] {
            for more in [1usize, 3, 7, 30] {
                for wide in [false, true] {
                    let line = |i: usize| if wide && i % 3 == 0 { alloc::format!("{i}:{}", "x".repeat(70)) } else { alloc::format!("{i}") };
                    let mut r = Seat::new(40, 8, sheet);
                    r.hears(&(0..20).map(|i| line(i) + "\r\n").collect::<String>());
                    let mut out = Vec::new();
                    r.p.feed(&mut r.v, (20..20 + more).map(|i| line(i) + "\r\n").collect::<String>().as_bytes(), &mut out);
                    for rec in out {
                        let left = matches!(rec, Record::ScrollOff { .. });
                        r.t.apply(rec);
                        if left {
                            break;
                        }
                    }
                    for cut in [false, true] {
                        if cut {
                            r.t.resize(cols, rows);
                        }
                        let (sb, live) = (&r.t.scrollback, r.t.live_block().0);
                        let items = sb.frozen_blocks().iter().chain([sb.open_block(), &live]).flat_map(|b| b.items.iter());
                        let text = items.map(|i| if let Item::Line(l) = i { l.cells.iter().map(|c| c.ch).collect() } else { String::new() });
                        let lines: Vec<(usize, String)> = text.filter_map(|l: String| Some((l.split(':').next()?.trim().parse().ok()?, l))).collect();
                        let heads: Vec<usize> = lines.iter().map(|l| l.0).collect();
                        let at = alloc::format!("{more} lines more, wide {wide}, now {cols}x{rows}, cut {cut}");
                        // What the new size drops off the screen is on its way.
                        assert!(heads.windows(2).all(|p| p[0] < p[1]), "{at}: {heads:?}");
                        let drops = cut && (cols < 40 || rows < 8);
                        assert!(drops || heads.len() >= 20, "{at}: nothing is lost: {heads:?}");
                        // And no line goes on in another's.
                        for (i, l) in &lines {
                            let all = line(*i);
                            assert!(all.starts_with(l.trim_end()) && (drops || l.len() >= all.len().min(40)), "{at}: {l:?}");
                        }
                        between += 1;
                    }
                }
            }
        }
        assert_eq!(between, 7 * 4 * 2 * 2);
    }

    /// A line that goes on when all of the screen has left is on the screen until the
    /// repaint, and one who begins to read there has it, once.
    #[test]
    fn half_a_line_over_a_bare_screen_is_a_row() {
        for sheet in &both_profiles() {
            let mut gs = GlyphSource::new_vendored(1024);
            for (rows, cells) in [(3usize, 200usize), (3, 230), (5, 400), (8, 900)] {
                let mut both = [Seat::new(40, rows, sheet), Seat::new(40, rows, sheet)];
                for r in both.iter_mut() {
                    r.hears(&(0..12).map(|i| alloc::format!("{i}\r\n")).collect::<String>());
                    r.sees(0, (264, 200), &mut gs, sheet);
                }
                let [a, b] = &mut both;
                let mut out = Vec::new();
                a.p.feed(&mut a.v, "w".repeat(cells).as_bytes(), &mut out);
                let left = out.swap_remove(0);
                let Record::ScrollOff { rows: gone, wrapped } = &left else { panic!("premise: rows leave first") };
                let there = gone.iter().flatten().filter(|c| c.ch == 'w').count();
                assert!(gone.len() >= rows && wrapped.last() == Some(&true), "premise: all leave, and the last goes on");
                b.t.apply(left.clone());
                b.t.apply(moved_up(&a.t, gone.len(), true, sheet.theme.terminal));
                a.t.apply(left);
                let [one, two] = [&mut *a, &mut *b].map(|r| r.sees(0, (264, 200), &mut gs, sheet));
                assert!(one == two, "{rows} rows, {cells} cells: the picture");
                let [one, two] = [a, b].map(|r| {
                    r.t.inspect();
                    whole(&r.t)
                });
                assert_eq!(one, two, "{rows} rows, {cells} cells");
                assert_eq!(one.lines().last(), Some(&*"w".repeat(there)), "{rows} rows, {cells} cells");
            }
        }
    }

    /// A clear made the screen a page of its own, and rows of it have left. A view at
    /// the end shows it as it was painted until the repaint, and a click finds what is
    /// there. One who begins to read has each row once.
    #[test]
    fn a_page_that_rows_have_left_says_where_its_rows_are() {
        let z = |b: &str| alloc::format!("\x1b]1936;v1;{b}\x1b\\");
        let file = |i: usize| z(&alloc::format!("obj;type=path;ref=/f{i}")) + &alloc::format!("file{i}") + &z("/obj") + "\r\n";
        let size = (264usize, 330usize);
        for sheet in &both_profiles() {
            let mut gs = GlyphSource::new_vendored(1024);
            let mut r = Seat::new(40, 8, sheet);
            r.hears(&(z("zone;k=output") + "old\r\n\x1b[2J\x1b[H" + (0..8).map(file).collect::<String>().trim_end()));
            let mut out = Vec::new();
            r.p.feed(&mut r.v, (String::from("\r\n") + &file(8)).as_bytes(), &mut out);
            let left = out.iter().position(|rec| matches!(rec, Record::ScrollOff { .. })).expect("premise: rows leave");
            out.drain(..=left).for_each(|rec| r.t.apply(rec));
            let over = r.t.over();
            assert!(r.t.pinned && over > 0, "premise: rows have left the page: {over}");
            r.sees(0, size, &mut gs, sheet);
            assert_eq!(r.t.live_laid.as_ref().unwrap().1.len(), 8, "the page as it was");
            let mut found: Vec<String> = Vec::new();
            let x = sheet.pad_x + sheet.raw_rule_w + sheet.raw_pad_x + 2;
            for y in 0..size.1 as i32 {
                if let Some(((_, top, _, high), _, to)) = r.t.object_at(x, y, sheet, &mut gs) {
                    assert!((top..top + high).contains(&y), "its place is the one pressed");
                    if found.last().is_none_or(|f| **f != *to) {
                        found.push(String::from(&*to));
                    }
                }
            }
            assert_eq!(found, (0..8).map(|i| alloc::format!("/f{i}")).collect::<Vec<_>>());
            r.t.inspect();
            let text = whole(&r.t);
            for i in 0..8 {
                assert_eq!(text.matches(&*alloc::format!("file{i}")).count(), 1, "{text:?}");
            }
        }
    }

    /// The rows of the screen below its text are not in the picture. The wheel takes
    /// the view and the caret where it does on a screen that ends with its text, and
    /// in a view as low as the margin under that too.
    #[test]
    fn the_wheel_goes_to_no_row_behind_the_text() {
        let z = |b: &str| alloc::format!("\x1b]1936;v1;{b}\x1b\\");
        for (n, sheet) in both_profiles().iter().enumerate() {
            let mut gs = GlyphSource::new_vendored(1024);
            let step = 3 * gs.mono_cell().1;
            // An empty row of prose has a line without height, one of plain text has a line.
            for (h, last, prose) in [54usize, 200].into_iter().flat_map(|h| [(h, "", false), (h, "", true), (h, "the last", false), (h, "the last", true)]) {
                let begins = if prose { z("zone;k=output") + &z("em;class=strong") + "it" + &z("/em") } else { String::from("it") };
                let lines = |n: usize| begins.clone() + &(0..n).map(|i| alloc::format!("{i}\r\n")).collect::<String>();
                let mut both = [Seat::new(40, 6, sheet), Seat::new(40, 10, sheet)];
                both[0].hears(&(lines(30) + last));
                both[1].hears(&(lines(34) + "\x1b[4A\x1b[J" + last));
                for r in both.iter_mut() {
                    assert_eq!((r.t.grid.content_rows(), r.t.scrollback.first_row()), (6, 25), "premise: the same text, and rows below it");
                    r.t.inspect();
                    go_row(&mut r.t, 20);
                    r.sees(0, (264, h), &mut gs, sheet);
                }
                for by in [5, 2, -1, -3, 1, -9, 1, -1, -1, 3, -2, -2, -9] {
                    let [one, two] = both.each_mut().map(|r| r.sees((r.su + by * step).max(0), (264, h), &mut gs, sheet));
                    let [a, b] = &both;
                    let at = alloc::format!("profile {n}, view {h}, last {last:?}, prose {prose}, by {by}");
                    assert_eq!((a.t.insp().unwrap().caret(), a.su), (b.t.insp().unwrap().caret(), b.su), "{at}");
                    assert!(one == two, "{at}: the picture");
                }
                let row = both[0].t.insp().unwrap().caret().0;
                assert!(both[0].su == 0 && (h > 54 || (28..=30).contains(&row)), "profile {n}: the wheel comes to the last rows: {row}");
            }
        }
    }

    /// A step of the wheel is one with the caret on an object as well, and that stays there
    /// while its line is in view, and holds the view no longer than that.
    #[test]
    fn a_step_from_an_object_is_a_step() {
        let z = |b: &str| alloc::format!("\x1b]1936;v1;{b}\x1b\\");
        let (w, h) = (600usize, 400usize);
        let [mut kept, mut left] = [0; 2];
        for (n, sheet) in both_profiles().iter().enumerate() {
            let mut gs = GlyphSource::new_vendored(1024);
            let step = 3 * gs.mono_cell().1;
            for files in [8usize, 100] {
                let file = |i: usize| String::from("| ") + &z(&alloc::format!("obj;type=path;ref=/f{i}")) + &alloc::format!("file{i}") + &z("/obj") + "    |\r\n";
                let lines = |of: &str| (0..80).map(|i| alloc::format!("{of} {i}\r\n")).collect::<String>();
                let listing = z("pre") + "+--------------+\r\n" + &(0..files).map(file).collect::<String>() + "+--------------+\r\n" + &z("/pre");
                let mut r = Seat::new(60, 8, sheet);
                r.hears(&(z("zone;k=output") + &lines("before") + &listing + &lines("behind")));
                for (forward, up, presses) in (0..12).map(|i| (i % 2 == 0, i / 2 % 2 == 0, [1, 2, 5][i / 4])) {
                    r.t.leave_inspection();
                    r.su = 0;
                    // Above the listing to go down, below it to go up.
                    r.t.inspect();
                    if forward {
                        go_row(&mut r.t, 20);
                    }
                    r.sees(0, (w, h), &mut gs, sheet);
                    for _ in 0..presses {
                        press(&mut r.t, if forward { "]o" } else { "[o" }, sheet, &mut gs);
                        r.sees(r.su, (w, h), &mut gs, sheet);
                    }
                    let object = |t: &Tile| t.insp().unwrap().on_objects_start(&view(t).scrollback);
                    assert!(object(&r.t), "premise");
                    for notch in 0..12 {
                        let (was, before) = (r.su, r.t.insp().unwrap().caret());
                        let (y, lh) = caret_at(&mut r.t, sheet, &mut gs);
                        let by = if up { step } else { -step };
                        r.sees(was + by, (w, h), &mut gs, sheet);
                        let at = alloc::format!("profile {n}, {files} files, forward {forward}, up {up}, {presses} objects on, notch {notch}");
                        assert_eq!(r.su - was, by, "{at}");
                        let shows = y + by >= 0 && y + by + lh <= h as i32;
                        assert_eq!(r.t.insp().unwrap().caret() == before, shows, "{at}");
                        (kept, left) = (kept + shows as i32, left + !shows as i32);
                    }
                }
            }
        }
        assert!(kept > 60 && left > 30, "premise: {kept} {left}");
    }

    /// A step from the end of the text counts from there, whatever held the view
    /// before the reader left it, and whatever landed since.
    #[test]
    fn a_step_from_the_end_counts_from_the_end() {
        let (w, h) = (600usize, 300usize);
        for (n, sheet) in both_profiles().iter().enumerate() {
            let mut gs = GlyphSource::new_vendored(1024);
            let step = 3 * gs.mono_cell().1;
            let lines = |a: usize, b: usize| (a..b).map(|i| alloc::format!("{i} {}\r\n", "word ".repeat(9))).collect::<String>();
            for (lands, cols, forgets) in [(0, 60, false), (40, 60, false), (0, 30, false), (40, 60, true)] {
                for read in [false, true] {
                    let mut r = Seat::new(60, 8, sheet);
                    r.hears(&(String::from("\x1b]1936;v1;zone;k=output\x1b\\") + &lines(0, 300)));
                    r.sees(0, (w, h), &mut gs, sheet);
                    if read {
                        r.t.inspect();
                        go_row(&mut r.t, 100);
                        r.sees(0, (w, h), &mut gs, sheet);
                        r.t.leave_inspection();
                    } else {
                        r.sees(2000, (w, h), &mut gs, sheet);
                    }
                    assert!(r.su > 1000, "premise: the view is far up");
                    // To the end by a key, and no frame before the wheel is turned.
                    r.su = 0;
                    if cols != 60 {
                        r.is_cut(cols, 8);
                    }
                    if forgets {
                        r.t.forget_history();
                    }
                    r.hears(&lines(300, 300 + lands));
                    r.sees(step, (w, h), &mut gs, sheet);
                    assert_eq!(r.su, step, "profile {n}, {lands} rows more, {cols} columns, forgotten {forgets}, read {read}");
                }
            }
        }
    }

    /// Output fills the page that a clear began. Between the rows and the repaint the
    /// page stays as it was: what the clear took away does not come back for a frame.
    #[test]
    fn a_page_that_output_fills_shows_nothing_from_before_the_clear() {
        let (w, h) = (480usize, 300usize);
        for (n, sheet) in both_profiles().iter().enumerate() {
            let mut gs = GlyphSource::new_vendored(1024);
            for (before, more) in [(80, 9), (80, 40), (3, 9), (80, 1000)] {
                let mut r = Seat::new(40, 8, sheet);
                let lines = |of: &str, n: usize| (0..n).map(|i| alloc::format!("{of} {i}\r\n")).collect::<String>();
                r.hears(&(lines("old", before) + "\x1b[2J\x1b[H" + &lines("new", 3)));
                let look = |t: &mut Tile, gs: &mut GlyphSource| {
                    let (mut cart, mut px, mut su) = (Cartoon::new(), vec![0u32; w * h], 0);
                    t.render(&mut cart, w, h, gs, sheet, &mut su);
                    cartoon::execute(&cart, &gs.packer.store, &cart.blobs, &mut px, w, None);
                    // But for the indicator, which says how long the history is.
                    let upto = w - crate::indicator::lane(sheet) as usize;
                    (0..h).flat_map(|y| px[y * w..][..upto].to_vec()).collect::<Vec<u32>>()
                };
                let page = look(&mut r.t, &mut gs);
                let mut out = Vec::new();
                r.p.feed(&mut r.v, lines("new", more).as_bytes(), &mut out);
                let (mut torn, mut last) = (0, page.clone());
                for rec in out {
                    let rows = matches!(rec, Record::ScrollOff { .. });
                    r.t.apply(rec);
                    last = look(&mut r.t, &mut gs);
                    torn += rows as i32;
                    assert!(!rows || last == page, "profile {n}, {before} lines before the clear, {more} more");
                }
                assert!(torn > 0 && last != page && !r.t.pinned, "premise: {torn}");
            }
        }
    }

    /// One who begins to read between the two has a text that goes on over the page: the
    /// rows that have left it stand above the others, and no page is kept with a hole.
    #[test]
    fn a_page_that_rows_have_left_is_read_as_one_text() {
        for (n, sheet) in both_profiles().iter().enumerate() {
            let mut gs = GlyphSource::new_vendored(1024);
            let mut r = Seat::new(40, 8, sheet);
            let lines = |of: core::ops::Range<usize>| of.map(|i| alloc::format!("new {i}\r\n")).collect::<String>();
            r.hears(&(String::from("old\r\n\x1b[2J\x1b[H") + &lines(0..3)));
            r.sees(0, (480, 300), &mut gs, sheet);
            assert!(r.t.pinned, "premise");
            let mut out = Vec::new();
            r.p.feed(&mut r.v, lines(3..12).as_bytes(), &mut out);
            for rec in out {
                let rows = matches!(rec, Record::ScrollOff { .. });
                r.t.apply(rec);
                if rows {
                    break;
                }
            }
            assert!(r.t.pinned && r.t.rows_came, "premise: the repaint is on its way");
            assert!(r.t.inspect());
            r.sees(0, (480, 300), &mut gs, sheet);
            let frame = &view(&r.t).frame;
            let above = frame.iter().any(|&(key, y, bh)| key != GRID_KEY && bh > 0 && y >= 0);
            assert!(above, "profile {n}: only the page is in view, {frame:?}");
        }
    }

    /// A press between the two waits for the repaint, and not for ever: on the screen the
    /// page still has the rows that have left it.
    #[test]
    fn a_press_waits_for_a_page_that_rows_have_left() {
        let sheet = &both_profiles()[0];
        let mut r = Seat::new(40, 8, sheet);
        let lines = |of: core::ops::Range<usize>| of.map(|i| alloc::format!("new {i}\r\n")).collect::<String>();
        for cleared in [true, true, false] {
            r.hears(&(String::from(if cleared { "old\r\n\x1b[2J\x1b[H" } else { "" }) + &lines(0..3)));
            assert!(r.t.pinned == cleared && !r.t.page.holds(1), "premise");
            let (mut out, mut came) = (Vec::new(), false);
            r.p.feed(&mut r.v, lines(3..12).as_bytes(), &mut out);
            for rec in out {
                came |= matches!(rec, Record::ScrollOff { .. });
                let shown = matches!(rec, Record::CellDiff { .. });
                r.t.apply(rec);
                assert_eq!(r.t.page.holds(1), cleared && came && !shown);
                came &= !shown;
            }
        }
        r.hears("\x1b[2J\x1b[H");
        r.t.apply(Record::ScrollOff { rows: vec![], wrapped: vec![] });
        assert!(r.t.page.holds(1) && !r.t.page.holds(1 + vt::SYNC_HOLD_NS) && !r.t.page.holds(2));
    }

    /// A program that says the same line over and over changes no cell. The rows that
    /// leave are gone from the screen all the same.
    #[test]
    fn a_screen_of_equal_lines_stays_whole() {
        let sheet = &both_profiles()[0];
        let mut gs = GlyphSource::new_vendored(1024);
        let mut r = Seat::new(20, 5, sheet);
        for k in 1..30usize {
            r.hears("y\r\n");
            assert_eq!(r.t.scrollback.rows_here(), 0, "after {k}");
            let text = flow_text(&r.t, sheet, &mut gs);
            assert_eq!(text.iter().filter(|l| l.trim() == "y").count(), k, "{text:?}");
        }
    }

    /// While a program goes on, the view of one who has scrolled up stands, and a step of
    /// the wheel moves it by a step, whatever is said between two frames.
    #[test]
    fn a_step_of_the_wheel_is_one_while_a_program_prints() {
        let (w, h) = (600usize, 400usize);
        for (n, sheet) in both_profiles().iter().enumerate() {
            let mut gs = GlyphSource::new_vendored(1024);
            let step = 3 * gs.mono_cell().1;
            let lines = |a: usize, b: usize| (a..b).map(|i| alloc::format!("{i}\r\n")).collect::<String>();
            for by in [0, step, -step] {
                for landing in [0usize, 1, 3, 4, 10, 40] {
                    let mut r = Seat::new(40, 8, sheet);
                    r.hears(&(String::from("\x1b]1936;v1;zone;k=output\x1b\\") + &lines(0, 1500)));
                    r.sees(0, (w, h), &mut gs, sheet);
                    let (top, _) = r.sees(200 * step, (w, h), &mut gs, sheet);
                    assert!(r.su == 200 * step && top > 100 * step, "premise: {top}");
                    for k in 0..12 {
                        r.hears(&lines(1500 + k * landing, 1500 + (k + 1) * landing));
                        let (now, _) = r.sees(r.su + by, (w, h), &mut gs, sheet);
                        assert_eq!(now, top - by * (k as i32 + 1), "profile {n}, {landing} rows a frame, {by} px, frame {k}");
                    }
                }
            }
        }
    }

    /// What lands and the wheel in one frame are the same as a frame for each: the
    /// view, every pixel. Whatever is said, also when the oldest rows go or all of
    /// them, when the grid is cut anew or a picture comes, and wherever the view is.
    #[test]
    fn the_wheel_and_what_lands_may_share_a_frame() {
        let (mut up, mut down, mut dropped, mut to_the_end, mut stood) = (0, 0, 0, 0, 0);
        for seed in 1..=12u32 {
            let sheet = &both_profiles()[seed as usize % 2];
            let mut gs = GlyphSource::new_vendored(1024);
            let mut rng = seed.wrapping_mul(0x9E37_79B9) | 1;
            let mut next = |k: u32| {
                rng ^= rng << 13;
                rng ^= rng >> 17;
                rng ^= rng << 5;
                (rng >> 7) % k
            };
            let (w, h) = (264usize, [60, 200, 330][next(3) as usize]);
            let step = 3 * gs.mono_cell().1;
            let rows = 3 + next(10) as usize;
            let mut both = [Seat::new(40, rows, sheet), Seat::new(40, rows, sheet)];
            let small = seed % 3 == 0;
            let first = random_output(&mut next, 1, 60);
            for r in both.iter_mut() {
                r.t.set_content_budget(if small { 40_000 } else { 32 << 20 });
                // A small budget has no room for a picture.
                for i in 1..if small { 1 } else { 3u32 } {
                    let tall = 90 * i * i;
                    assert!(r.t.place_image(i as u128, 64, tall, vec![0xFF33_6699; 64 * tall as usize]));
                }
                r.hears(&(String::from("\x1b]1936;v1;zone;k=output\x1b\\") + &first));
                r.sees(0, (w, h), &mut gs, sheet);
            }
            for k in 0..40 {
                let kind = [0, 1, 3][next(3) as usize];
                let many = [0, 1, 3, 12][next(4) as usize];
                let said = random_output(&mut next, kind, many);
                let (event, cols, tall) = (next(16), [30, 40, 52][next(3) as usize], 1 + next(500));
                for r in both.iter_mut() {
                    r.hears(&said);
                    match event {
                        0 => r.is_cut(cols, rows),
                        1 if !small => {
                            r.t.place_image(3, 64, tall, vec![0xFF99_6633; 64 * tall as usize]);
                        }
                        2 if k == 30 => r.t.forget_history(),
                        _ => {}
                    }
                }
                let was = both[0].su;
                assert_eq!(was, both[1].su);
                let to = (was + step * [0, 1, 1, 2, 5, -1, -1, -2, -9, -400][next(10) as usize]).max(0);
                // The one frame.
                let one = both[0].sees(to, (w, h), &mut gs, sheet);
                // The two.
                let (stands, _) = both[1].sees(was, (w, h), &mut gs, sheet);
                let to2 = if to == was { both[1].su } else if to == 0 { 0 } else { (both[1].su + to - was).max(0) };
                let two = both[1].sees(to2, (w, h), &mut gs, sheet);
                let at = alloc::format!("seed {seed}, step {k}, from {was} to {to}, view {h}, {} rows dropped", both[0].t.scrollback.rows_dropped());
                assert_eq!((one.0, both[0].su), (two.0, both[1].su), "{at}");
                let differ = (0..h).find(|&y| one.1[y * w..][..w] != two.1[y * w..][..w]);
                assert_eq!(differ, None, "{at}: row {differ:?} of the view");
                // The same frame of a view that nothing holds.
                both[1].t.held = None;
                let plain = both[1].sees(both[1].su, (w, h), &mut gs, sheet);
                let differ = (0..h).find(|&y| one.1[y * w..][..w] != plain.1[y * w..][..w]);
                assert_eq!(differ, None, "{at}: row {differ:?} of the view, without the hold");
                assert!(to <= was || one.0 <= stands, "{at}: up is up: {stands}, {}", one.0);
                assert!(to >= was || one.0 >= stands, "{at}: down is down: {stands}, {}", one.0);
                up += (to > was && many > 0) as i32;
                down += (to < was && to > 0 && many > 0) as i32;
                to_the_end += (to < was && to == 0) as i32;
                stood += (to == was && was > 0) as i32;
            }
            dropped += (both[0].t.scrollback.rows_dropped() > 0) as i32;
        }
        assert!(up > 60 && down > 20 && to_the_end > 10 && stood > 5 && dropped > 2, "premise: {up} {down} {to_the_end} {stood} {dropped}");
    }

    /// Takes the view of one who reads `t`, `h` high, by the wheel to its top and back. Every
    /// notch is a step, all that there is was in view, and the caret always is. Of each way:
    /// the notches, and those that left the caret on its line.
    fn wheel_all_over(t: &mut Tile, sheet: &Sheet, h: usize, of: &str) -> [[i32; 2]; 2] {
        let w = 264usize;
        let mut gs = GlyphSource::new_vendored(1024);
        let mut cart = Cartoon::new();
        let step = 3 * gs.mono_cell().1;
        t.inspect();
        let mut su = 0;
        let top = t.render(&mut cart, w, h, &mut gs, sheet, &mut su) - h as i32;
        assert!(su == 0 && top > 10 * h as i32, "premise: {of}: {top}");
        let ways = [true, false].map(|up| {
            let [mut notches, mut stayed] = [0; 2];
            // Of the whole flow, from its top: what was in view.
            let mut seen = vec![false; top as usize + h];
            let mut look = |su: i32| seen[(top - su) as usize..][..h].fill(true);
            look(su);
            while su != if up { top } else { 0 } {
                let was = su;
                su += if up { step } else { -step };
                let there = su.clamp(0, top);
                let before = t.insp().unwrap().caret();
                wheel(t, was, su);
                let content = t.render(&mut cart, w, h, &mut gs, sheet, &mut su);
                assert_eq!(content - h as i32, top, "premise: nothing is said meanwhile");
                let now = t.insp().unwrap().caret();
                let at = alloc::format!("{of}, up {up}, from {was}: {su}, {now:?}");
                assert_eq!(su, there, "a notch is a step: {at}");
                look(su);
                let (y, lh) = caret_at(t, sheet, &mut gs);
                let shows = |y: i32, lh: i32| y < h as i32 && y + lh > 0;
                // A view as low as the margin under the text has no line at its end.
                assert!(
                    shows(y, lh) || !view_lines(t, sheet, &mut gs).iter().any(|&(_, y, lh)| shows(y, lh)),
                    "the caret is in view: {at}, {y} {lh}"
                );
                notches += 1;
                stayed += (now == before) as i32;
            }
            let mut pieces = 0;
            for (row, y, high) in view_lines(t, sheet, &mut gs) {
                let piece = (y + top - su) as usize..(y + top - su + high) as usize;
                assert!(seen[piece.clone()].iter().all(|&s| s), "{of}, up {up}: {piece:?}, row {row}, was never in view");
                pieces += 1;
            }
            assert!(pieces > 60, "premise: {of}: {pieces}");
            [notches, stayed]
        });
        t.leave_inspection();
        ways
    }

    /// The view's edge keeps its place in a picture that gets another height, and
    /// its distance to one that begins under it.
    #[test]
    fn an_edge_goes_with_the_height_of_the_picture_that_it_is_in() {
        let held = |below: i32, tall: i32| Held { at: Place::Row { nth: 0, cut: 0 }, col: 0, below, y: 0, tall, scroll_up: 0 };
        for (below, tall, h, want) in [(300, 900, 450, 150), (300, 900, 1800, 600), (-30, 900, 450, -30), (0, 900, 450, 0), (30, 0, 20, 20), (10, 0, 20, 10), (-30, 0, 20, -30)] {
            assert_eq!(held(below, tall).edge(h), want, "{below} under the top of {tall}, now {h}");
        }
    }

    /// What a notch of the wheel costs a reader, whose caret has to be looked for, does not
    /// grow with the history: a few blocks, and of each a few lines.
    #[test]
    fn a_notch_of_the_wheel_lays_what_is_in_view() {
        let z = |b: &str| alloc::format!("\x1b]1936;v1;{b}\x1b\\");
        let (w, h) = (600usize, 300usize);
        for (n, sheet) in both_profiles().iter().enumerate() {
            let mut gs = GlyphSource::new_vendored(1024);
            let mut r = Seat::new(40, 8, sheet);
            r.hears(&(z("zone;k=output") + &(0..20_000).map(|i| alloc::format!("{i}\r\n")).collect::<String>()));
            let blocks = r.t.scrollback.frozen_blocks().len();
            assert!(blocks > 60, "premise: {blocks} blocks");
            r.t.inspect();
            let mut cart = Cartoon::new();
            let top = r.t.render(&mut cart, w, h, &mut gs, sheet, &mut 0) - h as i32;
            r.su = 0;
            for (k, to) in [400, top / 2, top / 2 + 400, top / 2 - 5000, top, top - 400, 0].into_iter().enumerate() {
                // What the caret takes, by the way the frame has it.
                let by = to - r.su;
                {
                    let Reader { i, still, .. } = &mut **r.t.reader.as_mut().unwrap();
                    let frame: Vec<_> = still.frame.iter().map(|&(key, y, bh)| (key, y + by, bh)).collect();
                    let [mut lays, mut lines] = [0; 2];
                    let was = i.caret();
                    i.view_moved();
                    i.come_along(&still.scrollback, &frame, (0, h as i32), sheet, &mut gs, |want, gs| {
                        let laid = still.lay_want(want, still.painted.width, sheet, gs);
                        (lays, lines) = (lays + 1, lines + laid.lines.len());
                        laid
                    });
                    let what = alloc::format!("profile {n}, step {k}: {was:?} to {:?}, {lays} blocks laid, {lines} lines kept", i.caret());
                    assert_ne!(i.caret(), was, "premise: {what}");
                    assert!((2..=12).contains(&lays) && lines < 200, "{what}");
                    i.shown(r.su, still.painted.shape);
                }
                r.sees(to, (w, h), &mut gs, sheet);
                assert_eq!(r.su, to, "premise");
                let (shown, laid) = (blocks_shown(view(&r.t), h).len(), view(&r.t).laid_last);
                // The tail, and one that the view was held by and has left.
                assert!(laid <= shown + 2, "profile {n}, step {k}: {laid} of {blocks} blocks laid, {shown} in view");
            }
        }
    }

    /// The blocks of the history that the last frame of `t` shows, `h` high.
    fn blocks_shown(t: &Tile, h: usize) -> Vec<u64> {
        let shown = |&&(key, y, bh): &&(u64, i32, i32)| key != GRID_KEY && bh > 0 && y + bh >= 0 && y <= h as i32;
        t.frame.iter().filter(shown).map(|f| f.0).collect()
    }

    /// A key that takes the caret out of the view moves that, and its frame lays no
    /// block more often than a notch's does: what it shows once. The next frame asks for
    /// the caret's line no more.
    #[test]
    fn a_key_that_scrolls_lays_what_shows_once() {
        let (w, h) = (600usize, 300usize);
        for (n, sheet) in both_profiles().iter().enumerate() {
            let mut gs = GlyphSource::new_vendored(1024);
            let mut r = Seat::new(40, 8, sheet);
            let said = (0..3_000).map(|i| alloc::format!("{i}\r\n")).collect::<String>();
            r.hears(&(String::from("\x1b]1936;v1;zone;k=output\x1b\\") + &said));
            r.t.inspect();
            go_row(&mut r.t, 1500);
            r.sees(0, (w, h), &mut gs, sheet);
            let holder = |t: &Tile| {
                let Some(Held { at: super::Place::Line(l), .. }) = t.held else { panic!("premise: held by a line of the history") };
                t.stands().find(|s| s.1.id == l.block).expect("premise").0
            };
            let [mut moved, mut stood] = [0; 2];
            for k in 0..400 {
                press(&mut r.t, if k < 200 { "3j" } else { "3k" }, sheet, &mut gs);
                let (held, was) = (holder(view(&r.t)), r.su);
                r.sees(was, (w, h), &mut gs, sheet);
                let shown = blocks_shown(view(&r.t), h);
                // The tail, the caret's block for its line, and one that the view was held
                // by and has left.
                let want = 2 + shown.len() + !shown.contains(&held) as usize;
                assert_eq!(view(&r.t).laid_last, want, "profile {n}, key {k}: from {was} to {}, held in {held}, shown {shown:?}", r.su);
                moved += (r.su != was) as i32;
                stood += (r.su == was) as i32;
                let now = r.su;
                r.sees(now, (w, h), &mut gs, sheet);
                assert_eq!((r.su, view(&r.t).laid_last), (now, 1 + shown.len()), "profile {n}, behind key {k}");
            }
            assert!(moved > 300 && stood > 5, "premise: {moved} {stood}");
            // The wheel over the program, from there to the top and against it.
            r.t.leave_inspection();
            r.sees(r.su + 1, (w, h), &mut gs, sheet);
            let step = 3 * gs.mono_cell().1;
            let mut at_top = 0;
            for k in 0..60 {
                if k == 40 {
                    r.sees(i32::MAX / 2, (w, h), &mut gs, sheet);
                }
                let (held, was) = (holder(&r.t), r.su);
                r.sees(was + step, (w, h), &mut gs, sheet);
                let shown = blocks_shown(&r.t, h);
                assert_eq!(r.t.laid_last, 1 + shown.len() + !shown.contains(&held) as usize, "profile {n}, notch {k}: from {was} to {}", r.su);
                at_top += (r.su == was) as i32;
            }
            assert_eq!(at_top, 20, "premise");
        }
    }

    /// The count of the blocks that a frame laid has the live screen twice where a
    /// picture among its cells asks for it again.
    #[test]
    fn a_picture_on_the_screen_has_that_laid_twice() {
        let (w, h) = (600usize, 300usize);
        let sheet = &both_profiles()[0];
        let mut gs = GlyphSource::new_vendored(1024);
        for picture in [false, true] {
            let mut r = Seat::new(60, 8, sheet);
            if picture {
                assert!(r.t.place_image(1, 64, 60, vec![0xFF33_6699; 64 * 60]));
            }
            r.hears("\x1b]1936;v1;zone;k=output\x1b\\one\r\n\x1b]1936;v1;obj;type=inline-image;ref=00000000000000000000000000000001\x1b\\caption\x1b]1936;v1;/obj\x1b\\\r\n");
            let mut cart = Cartoon::new();
            for _ in 0..2 {
                r.t.render(&mut cart, w, h, &mut gs, sheet, &mut 0);
            }
            assert_eq!(!cart.blobs.blobs.is_empty(), picture, "premise");
            assert_eq!(r.t.laid_last, 1 + picture as usize + blocks_shown(&r.t, h).len());
        }
    }

    /// Every key puts the caret out of the view until the next frame, and the wheel may be
    /// turned before that. One frame then shows what two do: the view goes to the caret,
    /// and by the step from there.
    #[test]
    fn a_notch_may_come_before_the_frame_that_shows_the_caret() {
        let [mut above, mut below, mut within] = [0; 3];
        for seed in 1..=8u32 {
            let sheet = &both_profiles()[seed as usize % 2];
            let mut gs = GlyphSource::new_vendored(1024);
            let mut rng = seed.wrapping_mul(0x9E37_79B9) | 1;
            let mut next = |k: u32| {
                rng ^= rng << 13;
                rng ^= rng >> 17;
                rng ^= rng << 5;
                (rng >> 7) % k
            };
            let (w, h) = (264usize, [60, 200, 330][next(3) as usize]);
            let step = 3 * gs.mono_cell().1;
            let first = String::from("\x1b]1936;v1;zone;k=output\x1b\\") + &random_output(&mut next, 1, 60);
            let mut both = [Seat::new(40, 8, sheet), Seat::new(40, 8, sheet)];
            for r in both.iter_mut() {
                r.hears(&first);
                r.sees(0, (w, h), &mut gs, sheet);
                r.t.inspect();
            }
            let rows = both[0].t.insp().unwrap().row_count() as u32;
            for k in 0..60 {
                let to = step * next(60) as i32;
                for r in both.iter_mut() {
                    r.sees(to, (w, h), &mut gs, sheet);
                }
                let row = if next(3) == 0 { rows as usize - 1 } else { next(rows) as usize };
                both.iter_mut().for_each(|r| go_row(&mut r.t, row));
                let was = both[0].su;
                assert_eq!(was, both[1].su);
                let to = (was + step * [1, 1, 2, 5, -1, -1, -2][next(7) as usize]).max(0);
                if to == was {
                    continue;
                }
                let one = both[0].sees(to, (w, h), &mut gs, sheet);
                both[1].sees(was, (w, h), &mut gs, sheet);
                match both[1].su.cmp(&was) {
                    core::cmp::Ordering::Greater => above += 1,
                    core::cmp::Ordering::Less => below += 1,
                    core::cmp::Ordering::Equal => within += 1,
                }
                let to2 = (both[1].su + to - was).max(0);
                let two = both[1].sees(to2, (w, h), &mut gs, sheet);
                let at = alloc::format!("seed {seed}, step {k}, from {was} to {to}, view {h}, the caret from row {row}");
                let [a, b] = both.each_ref().map(|r| (r.su, r.t.insp().unwrap().caret()));
                assert_eq!((one.0, a), (two.0, b), "{at}");
                assert_eq!(b.0, to2.min(b.0 + two.0.max(0)), "{at}: a notch moves the view by its step");
                let differ = (0..h).find(|&y| one.1[y * w..][..w] != two.1[y * w..][..w]);
                assert_eq!(differ, None, "{at}: row {differ:?} of the view");
            }
        }
        assert!(above > 40 && below > 40 && within > 5, "premise: {above} {below} {within}");
    }

    /// A tile that gets lower moves no caret and no end of a selection, whatever moved the
    /// view last: the view goes to where the caret is.
    #[test]
    fn a_lower_tile_shows_the_caret_where_it_was() {
        let (w, h) = (600usize, 300usize);
        for (n, sheet) in both_profiles().iter().enumerate() {
            let mut gs = GlyphSource::new_vendored(1024);
            let step = 3 * gs.mono_cell().1;
            let mut r = Seat::new(40, 8, sheet);
            r.hears(&(0..300).map(|i| alloc::format!("{i}\r\n")).collect::<String>());
            r.t.inspect();
            r.sees(0, (w, h), &mut gs, sheet);
            for by_wheel in [true, false] {
                let at = alloc::format!("profile {n}, the wheel last: {by_wheel}");
                go_row(&mut r.t, 150);
                r.sees(r.su, (w, h), &mut gs, sheet);
                let to = if by_wheel { r.su + 2 * step } else { r.su };
                if !by_wheel {
                    go_row(&mut r.t, 156);
                }
                let top = r.sees(to, (w, h), &mut gs, sheet).0;
                let row = r.t.insp().unwrap().caret().0;
                assert_eq!(row, if by_wheel { 150 } else { 156 }, "premise, {at}: it shows");
                let (y, _) = caret_at(&mut r.t, sheet, &mut gs);
                assert!(y > step, "premise, {at}: at {y}, under what will show");
                let now = r.sees(r.su, (w, step as usize), &mut gs, sheet).0;
                let caret = r.t.insp().unwrap().caret().0;
                assert!(now != top && caret == row, "{at}: the view from {top} to {now}, the caret from {row} to {caret}");
                let (y, lh) = caret_at(&mut r.t, sheet, &mut gs);
                assert!(y >= 0 && y + lh <= step, "{at}: the caret at {y}, {lh} high");
            }
        }
    }

    /// Where no line shows whole, a notch leaves the caret on one that shows, and there it and
    /// the view stay in every frame after that.
    #[test]
    fn a_caret_between_two_that_are_cut_stays_on_one() {
        let (w, h) = (264usize, 300usize);
        let mut cut = 0;
        for (n, sheet) in both_profiles().iter().flat_map(|s| [s, s]).enumerate() {
            let mut gs = GlyphSource::new_vendored(1024);
            let mut cart = Cartoon::new();
            let mut t = view_high_things(sheet, n % 2 == 1, h);
            t.inspect();
            let top = t.render(&mut cart, w, h, &mut gs, sheet, &mut 0) - h as i32;
            let (mut su, step) = (0, 3 * gs.mono_cell().1);
            for by in [step, -step] {
                while (0..=top).contains(&(su + by)) {
                    wheel(&mut t, su, su + by);
                    su += by;
                    t.render(&mut cart, w, h, &mut gs, sheet, &mut su);
                    let was = (su, t.insp().unwrap().caret());
                    let (y, lh) = caret_at(&mut t, sheet, &mut gs);
                    cut += (y < 0 || y + lh > h as i32) as i32;
                    for k in 0..4 {
                        // Also under a step of the wheel that has no way to go.
                        if k > 1 {
                            t.view_moved();
                        }
                        t.render(&mut cart, w, h, &mut gs, sheet, &mut su);
                        assert_eq!((su, t.insp().unwrap().caret()), was, "profile {n}, by {by}");
                    }
                }
            }
        }
        assert!(cut > 40, "premise: {cut}");
    }

    /// What the budget drops under a reader moves neither the view nor the caret, also where no
    /// line shows whole: the text that is left stands as it did.
    #[test]
    fn what_the_budget_drops_moves_no_view() {
        let (w, h) = (264usize, 300usize);
        for (n, sheet) in both_profiles().iter().enumerate() {
            let mut gs = GlyphSource::new_vendored(1024);
            let mut cart = Cartoon::new();
            let mut t = view_high_things(sheet, true, h);
            t.inspect();
            t.render(&mut cart, w, h, &mut gs, sheet, &mut 0);
            let (mut su, step, mut cut) = (0, 3 * gs.mono_cell().1, 0);
            while su < 1500 {
                wheel(&mut t, su, su + step);
                su += step;
                t.render(&mut cart, w, h, &mut gs, sheet, &mut su);
                let (y, lh) = caret_at(&mut t, sheet, &mut gs);
                if y >= 0 && y + lh <= h as i32 {
                    continue;
                }
                cut += 1;
                let (was, gone) = ((su, t.insp().unwrap().caret()), t.scrollback.blocks_dropped());
                t.scrollback.set_max_cost(t.scrollback.counted() - 1);
                t.keep_up();
                assert_eq!(t.scrollback.blocks_dropped(), gone + 1, "premise");
                t.render(&mut cart, w, h, &mut gs, sheet, &mut su);
                assert_eq!((su, t.insp().unwrap().caret()), was, "profile {n}, at {y}, {lh} high");
            }
            assert!(cut > 1, "premise: {cut}");
        }
    }

    /// A search text that is given up before any frame has shown the inspection takes the view
    /// back to where it stood; one asked for with a caret that no frame has shown yet, to that.
    #[test]
    fn a_search_given_up_at_once_goes_back_to_what_was_shown() {
        let (w, h) = (600usize, 300usize);
        for (n, sheet) in both_profiles().iter().enumerate() {
            let mut gs = GlyphSource::new_vendored(1024);
            let mut r = Seat::new(40, 8, sheet);
            r.hears(&(0..300).map(|i| alloc::format!("{i}\r\n")).collect::<String>());
            r.sees(0, (w, h), &mut gs, sheet);
            let top = r.sees(1000, (w, h), &mut gs, sheet).0;
            r.t.inspect();
            press(&mut r.t, "/25", sheet, &mut gs);
            search_ends(&mut r.t);
            press(&mut r.t, "\x1b", sheet, &mut gs);
            assert_eq!(r.sees(r.su, (w, h), &mut gs, sheet).0, top, "profile {n}");
            go_row(&mut r.t, 20);
            press(&mut r.t, "/250", sheet, &mut gs);
            search_ends(&mut r.t);
            press(&mut r.t, "\x1b", sheet, &mut gs);
            r.sees(r.su, (w, h), &mut gs, sheet);
            let (y, lh) = caret_at(&mut r.t, sheet, &mut gs);
            assert_eq!(r.t.insp().unwrap().caret().0, 20, "profile {n}");
            assert!(y >= 0 && y + lh <= h as i32, "profile {n}: the caret at {y}");
        }
    }

    /// A search text given up takes the view back to where that was asked for; a notch that
    /// comes before the frame which shows that, on whichever side of the key, counts from there.
    #[test]
    fn a_notch_beside_a_search_given_up_counts_from_home() {
        let (w, h) = (600usize, 300usize);
        for (n, sheet) in both_profiles().iter().enumerate() {
            let mut gs = GlyphSource::new_vendored(1024);
            let step = 3 * gs.mono_cell().1;
            let mut r = Seat::new(40, 8, sheet);
            r.hears(&(0..300).map(|i| alloc::format!("{i}\r\n")).collect::<String>());
            r.t.inspect();
            r.sees(0, (w, h), &mut gs, sheet);
            for (k, by) in [step, -step, 0].into_iter().flat_map(|by| [(0, by), (1, by)]) {
                go_row(&mut r.t, 150);
                r.sees(r.su, (w, h), &mut gs, sheet);
                let home = r.su;
                press(&mut r.t, "/250", sheet, &mut gs);
                search_ends(&mut r.t);
                r.sees(r.su, (w, h), &mut gs, sheet);
                let there = r.su;
                assert!((home - there).abs() > h as i32, "premise: from {home} to {there}");
                if k == 0 {
                    press(&mut r.t, "\x1b", sheet, &mut gs);
                    r.sees(there + by, (w, h), &mut gs, sheet);
                } else {
                    wheel(&mut r.t, there, there + by);
                    r.su = there + by;
                    press(&mut r.t, "\x1b", sheet, &mut gs);
                    r.sees(r.su, (w, h), &mut gs, sheet);
                }
                assert_eq!(r.su, home + by, "profile {n}, the key {}: from {there}", ["first", "last"][k]);
            }
        }
    }

    /// Who begins to read finds the view where it stood, on the screen or in the history,
    /// also when the program has spoken since the last frame.
    #[test]
    fn a_reader_begins_in_the_view_that_was_shown() {
        let (w, h) = (264usize, 100usize);
        for (n, sheet) in both_profiles().iter().enumerate() {
            let mut gs = GlyphSource::new_vendored(1024);
            let [mut screen, mut history] = [0; 2];
            for up in 1..=30 {
                for said in [0, 1, 3, 20] {
                    let mut r = Seat::new(40, 14, sheet);
                    let line = |i: i32| alloc::format!("{i} {}\r\n", "long ".repeat((i % 3) as usize * 6));
                    r.hears(&(0..40).map(line).collect::<String>());
                    r.sees(0, (w, h), &mut gs, sheet);
                    let top = r.sees(up * 17, (w, h), &mut gs, sheet).0;
                    match r.t.held.expect("premise: held").at {
                        Place::Row { .. } => screen += 1,
                        Place::Line(_) => history += 1,
                        Place::Tail { .. } => unreachable!("nobody reads"),
                    }
                    r.hears(&(40..40 + said).map(line).collect::<String>());
                    assert!(r.t.inspect());
                    let now = r.sees(r.su, (w, h), &mut gs, sheet).0;
                    assert_eq!(now, top, "profile {n}, {} px up, {said} lines since", up * 17);
                }
            }
            assert!(screen > 20 && history > 20, "premise: {screen} {history}");
        }
    }

    /// Where the caret goes with the wheel: nowhere from a line that shows whole or fills the
    /// view; else to the next one towards the view that does, if there is one.
    #[test]
    fn the_caret_follows_to_the_nearest_line_in_view() {
        let (w, h) = (264usize, 200usize);
        for (n, sheet) in both_profiles().iter().flat_map(|s| [s, s]).enumerate() {
            let mut gs = GlyphSource::new_vendored(1024);
            let mut cart = Cartoon::new();
            let mut t = tall_things(sheet, n % 2 == 1);
            assert_eq!(t.scrollback.frozen_blocks().len() > 7, n % 2 == 1, "premise: each in a block of its own");
            t.inspect();
            let top = t.render(&mut cart, w, h, &mut gs, sheet, &mut 0) - h as i32;
            let rows = t.insp().unwrap().row_count();
            let [mut stayed, mut went, mut cut] = [0; 3];
            // Every line at its place in a view that is at the end.
            let lines = view_lines(&mut t, sheet, &mut gs);
            for at in (0..top + 90).step_by(593).chain([sheet.pad_bottom + 1, 30, 60]) {
                let by = at.min(top);
                let good = |&(_, y, lh): &(usize, i32, i32)| {
                    let (y, end) = (y + by, h as i32);
                    y >= 0 && y + lh <= end || y <= 0 && y + lh >= end
                };
                for c in (0..rows).step_by(3).chain([rows - 1]) {
                    let mut su = 0;
                    go_row(&mut t, c);
                    t.render(&mut cart, w, h, &mut gs, sheet, &mut su);
                    wheel(&mut t, su, at);
                    let turned = su != at;
                    su = at;
                    t.render(&mut cart, w, h, &mut gs, sheet, &mut su);
                    if !turned {
                        continue;
                    }
                    assert_eq!(su, by);
                    // `go_row` stands on the row's first line.
                    let from = lines.iter().position(|l| l.0 == c).expect("a line for each row");
                    let (y, lh) = caret_at(&mut t, sheet, &mut gs);
                    let row = t.insp().unwrap().caret().0;
                    let what = alloc::format!("profile {n}, {at} up, from row {c} to {row}, now {y} {lh}");
                    if good(&lines[from]) {
                        assert_eq!((row, y), (c, lines[from].1 + by), "{what}");
                        stayed += 1;
                        continue;
                    }
                    let mut ahead: Vec<_> = if lines[from].1 + by < 0 { lines[from + 1..].iter().collect() } else { lines[..from].iter().rev().collect() };
                    ahead.retain(|l| l.2 > 0);
                    if let Some(want) = ahead.into_iter().find(|l| good(l)) {
                        assert_eq!((row, y, lh), (want.0, want.1 + by, want.2), "{what}");
                        went += 1;
                    } else {
                        assert!(y < h as i32 && y + lh > 0, "{what}");
                        cut += 1;
                    }
                }
            }
            assert!(stayed > 5 && went > 100, "premise: {stayed} {went} {cut}");
        }
    }

    /// Pictures arrive behind their captions. The view that a caption holds is
    /// held by that caption's picture then, not by another one's.
    #[test]
    fn a_caption_that_holds_the_view_becomes_its_own_picture() {
        let z = |b: &str| alloc::format!("\x1b]1936;v1;{b}\x1b\\");
        let lines = |a: usize, b: usize| (a..b).map(|i| alloc::format!("line {i}\r\n")).collect::<String>();
        let caption = |i: u128| z(&alloc::format!("obj;type=inline-image;ref={i:032x}")) + &alloc::format!("caption {i}") + &z("/obj") + "\r\n";
        let (rows, w, h) = (8usize, 264usize, 200usize);
        for (n, sheet) in both_profiles().iter().enumerate() {
            let mut gs = GlyphSource::new_vendored(1024);
            let mut cart = Cartoon::new();
            let mut v = vt::Vt::with_palette(40, rows, libhalcyon::theme::daylight_palette());
            v.set_capture_events(true);
            let mut p = kaua_term::Producer::new(&v);
            let mut t = daylight_tile(40, rows);
            let view = lines(0, 30) + &caption(1) + &caption(2) + &lines(32, 100);
            seam_step(&mut t, &mut p, &mut v, (z("zone;k=prompt") + "$ " + &seam_command("view", &view)).as_bytes());
            let mut su = 0;
            let content = t.render(&mut cart, w, h, &mut gs, sheet, &mut su);
            let top = (1..content)
                .find_map(|up| {
                    (su, t.held) = (up, None);
                    t.render(&mut cart, w, h, &mut gs, sheet, &mut su);
                    pieces_seen(&t, (w, h), sheet, &mut gs).first().filter(|p| p.1 == "caption 2").map(|p| p.0)
                })
                .expect("premise: a view that begins at the second caption");
            for id in [1u128, 2] {
                assert!(t.place_image(id, 30, 300 + id as u32, vec![0xFF33_6699; 30 * (300 + id as usize)]));
            }
            t.render(&mut cart, w, h, &mut gs, sheet, &mut su);
            let flow = whole_flow(&t, t.painted.width, sheet, &mut gs);
            let pictures: Vec<(i32, u32)> = flow
                .iter()
                .zip(t.frame.iter())
                .flat_map(|((_, laid), &(_, y, _))| laid.images.iter().map(move |i| (y + i.y, laid.image_size(i).1)))
                .collect();
            assert_eq!(pictures.iter().map(|p| p.1).collect::<Vec<_>>(), [301, 302], "premise");
            assert_eq!(pictures[1].0, top, "profile {n}");
        }
    }

    /// A picture is fitted to the width and so often higher than its tile: a
    /// reader inside it has no line in view. The picture stands while a program
    /// speaks below, whatever that is, and at another width the view's edge is
    /// at the same place of the picture.
    #[test]
    fn a_view_inside_a_picture_stays_at_the_same_place_of_it() {
        let z = |b: &str| alloc::format!("\x1b]1936;v1;{b}\x1b\\");
        let lines = |a: usize, b: usize| (a..b).map(|i| alloc::format!("line {i} {}\r\n", "long ".repeat(i % 9))).collect::<String>();
        let (rows, w, h) = (8usize, 264usize, 200usize);
        let mut refitted = 0;
        for (n, sheet) in both_profiles().iter().enumerate() {
            let mut gs = GlyphSource::new_vendored(1024);
            let mut cart = Cartoon::new();
            // The picture's size; whether it is the last of its command; how many
            // lines are said behind it: with few its row is still on the screen.
            for (iw, ih, last, behind) in [(64, 900, false, 40), (64, 900, true, 40), (300, 1500, false, 40), (300, 1500, true, 40),
                (64, 900, false, 1), (64, 900, true, 1)] {
                for what in ["lines", "a document", "a failure", "narrower", "wider"] {
                    let at = alloc::format!("profile {n}, {iw}x{ih}, last {last}, {behind} lines behind it, {what}");
                    if behind == 1 && (what == "narrower" || what == "wider") {
                        continue; // rows of a screen that is cut anew hold nothing
                    }
                    let mut v = vt::Vt::with_palette(40, rows, libhalcyon::theme::daylight_palette());
                    v.set_capture_events(true);
                    let mut p = kaua_term::Producer::new(&v);
                    let mut t = daylight_tile(40, rows);
                    assert!(t.place_image(1, iw, ih, vec![0xFF33_6699; (iw * ih) as usize]));
                    let picture = z(&alloc::format!("obj;type=inline-image;ref={:032x}", 1)) + "caption" + &z("/obj") + "\r\n";
                    let view = lines(0, 30) + &picture + &if last { String::new() } else { lines(30, 30 + behind) };
                    let said = z("zone;k=prompt") + "$ " + &seam_command("view", &view);
                    seam_step(&mut t, &mut p, &mut v, said.as_bytes());
                    seam_step(&mut t, &mut p, &mut v, (String::from("next\r\n") + &z("/zone") + &z("zone;k=output") + &lines(60, 60 + behind)).as_bytes());
                    // Where the picture is: its top, how high it is.
                    let place = |t: &Tile, gs: &mut GlyphSource| {
                        let flow = whole_flow(t, t.painted.width, sheet, gs);
                        let mut all = flow.iter().zip(t.frame.iter()).flat_map(|((_, laid), &(_, y, _))| {
                            laid.images.iter().map(move |i| (y + i.y, laid.image_size(i).1 as i32))
                        });
                        let one = all.next().expect("the picture");
                        assert!(all.next().is_none());
                        one
                    };
                    let mut su = 1;
                    t.render(&mut cart, w, h, &mut gs, sheet, &mut su);
                    su += -400 - place(&t, &mut gs).0;
                    t.held = None;
                    t.render(&mut cart, w, h, &mut gs, sheet, &mut su);
                    let (top, tall) = place(&t, &mut gs);
                    assert!(top == -400 && top + tall > h as i32, "premise: {at}: only the picture shows, {top} {tall}");
                    let on_screen = matches!(t.held.unwrap().at, Place::Row { .. });
                    assert_eq!(on_screen, behind == 1, "premise: {at}");
                    let mut w2 = w;
                    match what {
                        "lines" => seam_step(&mut t, &mut p, &mut v, lines(100, 130).as_bytes()),
                        "a document" => seam_step(&mut t, &mut p, &mut v, (z("em;class=strong") + "x" + &z("/em") + "\r\n").as_bytes()),
                        "a failure" => seam_step(&mut t, &mut p, &mut v, (z("mark;k=exit;code=3") + &z("/zone") + &z("zone;k=prompt") + "$ " + &"\r\n".repeat(9)).as_bytes()),
                        _ => {
                            let cols = if what == "wider" { 50 } else { 30 };
                            w2 = cols * w / 40;
                            t.resize(cols, rows);
                            for rec in seam_resized(&mut p, &mut v, cols, rows) {
                                t.apply(rec);
                            }
                        }
                    }
                    for _ in 0..2 {
                        t.render(&mut cart, w2, h, &mut gs, sheet, &mut su);
                        let (now, high) = place(&t, &mut gs);
                        assert!((now * tall - top * high).abs() <= tall, "{at}: {top} of {tall} was at the edge, {now} of {high} is");
                        refitted += (high != tall) as i32;
                    }
                }
            }
        }
        assert!(refitted >= 16, "premise: {refitted}");
    }

    /// Everything that a tile's flow shows, the history and the live screen as
    /// one: each line's place with its pieces, each picture's, and what the
    /// rectangles put on each row of pixels.
    #[derive(PartialEq, Debug, Default)]
    struct Shown {
        lines: Vec<(i32, i32, i32, Vec<(i32, i32, u32, usize)>)>,
        grounds: Vec<Vec<(i32, u32, u32)>>,
    }

    fn shown(t: &Tile, w: i32, sheet: &Sheet, gs: &mut GlyphSource) -> Shown {
        let mut out = Shown::default();
        let mut at = 0;
        for (_, laid) in whole_flow(t, w, sheet, gs) {
            for l in laid.lines.iter().filter(|l| l.h > 0) {
                let segs = l.segs.iter().map(|s| (s.x, s.x_end, s.color, s.len as usize)).collect();
                out.lines.push((at + l.y, l.h, at + l.baseline, segs));
            }
            for y in 0..laid.height {
                let here = laid.rects.iter().filter(|r| y >= r.y && y < r.y + r.h as i32);
                let mut row: Vec<_> = here.map(|r| (r.x, r.w, r.color)).collect();
                row.sort_unstable();
                row.dedup();
                out.grounds.push(row);
            }
            at += laid.height;
        }
        out
    }

    /// What a command says: `kind` 0 is a plain program, 1 one that uses the
    /// document's means as well, 2 one that does now and then (a tile knows
    /// its last 32 tables, and the tall screen may show no more), 3 one that
    /// also goes back up and changes what it said. `n` pieces, each its own by
    /// its number.
    fn random_output(next: &mut dyn FnMut(u32) -> u32, kind: u32, n: u32) -> String {
        let z = |b: &str| alloc::format!("\x1b]1936;v1;{b}\x1b\\");
        let mut s = String::new();
        for i in 0..n {
            let all = kind % 2 == 1 || kind == 2 && next(16) == 0;
            match next(if kind == 3 { 36 } else if all { 31 } else { 5 }) {
                0 | 1 => s += &alloc::format!("plain {i}\r\n"),
                2 => s += "\r\n",
                3 => s += &alloc::format!("{i} {}\r\n", "long ".repeat(6 + next(20) as usize)),
                4 => s += &alloc::format!("\x1b[41m{i}\x1b[m on red\r\n"),
                5 => s += &alloc::format!("{}strong {i}{} and not\r\n", z("em;class=strong"), z("/em")),
                6 => s += &alloc::format!("{}/f{i}{}\r\n", z(&alloc::format!("obj;type=path;ref=/f{i}")), z("/obj")),
                7 => s += &alloc::format!("{}Head {i}{}\r\n", z("hdr;level=2"), z("/hdr")),
                8 => s += &alloc::format!("{}Title {i}{}\r\n{}a deck{}\r\n", z("hdr;level=1;class=title"), z("/hdr"), z("em;class=dim"), z("/em")),
                9 | 10 => {
                    let headed = next(3) == 0;
                    s += &z(["table;cols=lr", "table;cols=ll", "table;cols=lr;hdr=1"][if headed { 2 } else { next(2) as usize }]);
                    for r in 0..1 + next(5) {
                        let cell = |t: &str| z("cell") + t + &z("/cell");
                        s += &(z("row") + &cell(&alloc::format!("n{i}.{r}{}", "x".repeat(next(5) as usize))) + "    " + &cell(&alloc::format!("{}", r * 111)) + &z("/row") + "\r\n");
                    }
                    s += &z("/table");
                }
                11 => {
                    s += &z("pre");
                    for r in 0..1 + next(4) {
                        s += &if r == 1 { String::from("\r\n") } else { alloc::format!("  code {i}.{r}\r\n") };
                    }
                    s += &z("/pre");
                }
                12 => {
                    s += &z("aside");
                    for r in 0..1 + next(3) {
                        s += &if r == 1 { String::from("\r\n") } else { alloc::format!("beside {i}.{r}\r\n") };
                    }
                    s += &z("/aside");
                }
                13 => s += &z("rule"),
                // A line written over, and one that is cut by a frame.
                14 => s += &alloc::format!("{i} of 9\r{i} of 10, done\r\n"),
                15 => s += &alloc::format!("before {i}{}behind it\r\n", z("rule")),
                16 => s += &alloc::format!("{}one {i}\r\n\r\ntwo{} and three\r\n", z("em;class=strong"), z("/em")),
                17 => s += &alloc::format!("see {}/a/{}{i}{} there\r\n", z(&alloc::format!("obj;type=path;ref=/a{i}")), "long/".repeat(3 + next(12) as usize), z("/obj")),
                // Frames that nobody closes, or that were never opened.
                18 => s += &alloc::format!("{}  left open {i}\r\n", z(["pre", "aside", "em;class=dim", "hdr;level=2", "table;cols=lr"][next(5) as usize])),
                19 => s += &z(["/pre", "/aside", "/em", "/hdr", "/table", "/row", "/obj"][next(7) as usize]),
                // A program's own mark, and a zone in the zone.
                20 => s += &z(["mark;k=exit;code=3", "mark;k=cmd;text=it"][next(2) as usize]),
                21 => s += &alloc::format!("{}inner {i}\r\n{}", z("zone;k=output"), z("/zone")),
                22 => s += &"\r\n".repeat(2 + next(5) as usize),
                // Text that is of no zone, and a rule that no zone holds.
                23 => s += &alloc::format!("{}loose {i}\r\n{}", z("/zone"), z("zone;k=output")),
                24 => s += &alloc::format!("{}{}ruled {i}\r\n{}", z("rule"), z("/zone"), z("zone;k=output")),
                25 => s += &alloc::format!("{}{}loose {i}\r\n{}", z("/zone"), z("mark;k=exit;code=5"), z("zone;k=output")),
                26 => s += &alloc::format!("{}caption {i}{}\r\n", z(&alloc::format!("obj;type=inline-image;ref={:032x}", 1 + next(3))), z("/obj")),
                // Within a line: letters out and blanks in, its end erased.
                27 => s += &alloc::format!("abcdef {i}\x1b[3D\x1b[P\x1b[2@z\r\n"),
                28 => s += &alloc::format!("over {i} and more\r\x1b[4C\x1b[K\r\n"),
                29 => s += "\x1b[44m\x1b[K\x1b[m\r\n",
                31 => s += &alloc::format!("a {i}\r\nb {i}\r\n\x1b[2A\x1b[2KA {i}\x1b[2B\r"),
                32 => s += &alloc::format!("gone {i}\r\n\x1b[1A\x1b[2Kstays {i}\r\n"),
                33 => s += &alloc::format!("p {i}\r\nq {i}\r\n\x1b[1A\x1b[Lin {i}\x1b[1B\r"),
                34 => s += &alloc::format!("p {i}\r\nq {i}\r\n\x1b[2A\x1b[M\x1b[1B\r"),
                35 => s += "\x1b[J",
                _ => s += &alloc::format!("\u{6f22}\u{5b57}\t{i} \u{e9}\r\n"),
            }
        }
        s
    }

    /// A tile of few rows and one whose screen holds everything are told the
    /// same: `commands` commands of up to `pieces` pieces each, in chunks of up
    /// to `chunk` bytes, now and then cut anew to one of `widths`. After each
    /// chunk both show the same, from the oldest line to the prompt. Returns
    /// how many rows have left the small screen, and how often it was cut.
    fn one_flow(sheet: &Sheet, seed: u32, rows: [usize; 2], (commands, kind, pieces): (u32, u32, u32), chunk: u32, widths: &[usize]) -> (u64, u64) {
        let w = 264;
        let mut gs = GlyphSource::new_vendored(1024);
        let mut cart = Cartoon::new();
        let mut rng = seed.wrapping_mul(0x9E37_79B9);
        let mut next = |k: u32| {
            rng ^= rng << 13;
            rng ^= rng >> 17;
            rng ^= rng << 5;
            (rng >> 7) % k
        };
        let mut both = rows.map(|rows| {
            let mut v = vt::Vt::with_palette(40, rows, libhalcyon::theme::daylight_palette());
            v.set_capture_events(true);
            let p = kaua_term::Producer::new(&v);
            let mut t = daylight_tile(40, rows);
            // Two of the three pictures that a program names.
            for id in 1..=2 {
                assert!(t.place_image(id, 30, 20 * id as u32, vec![0xFF33_6699; 600 * id as usize]));
            }
            (t, p, v)
        });
        let mut said = String::from("\x1b]1936;v1;zone;k=prompt\x1b\\$ ");
        for c in 0..commands {
            let (kind, pieces) = (next(3).min(1) * kind, next(pieces + 1));
            let output = random_output(&mut next, kind, pieces);
            let code = if next(3) == 0 { 7 } else { 0 };
            said += &seam_command(&alloc::format!("cmd {c}"), &output).replace("code=0", &alloc::format!("code={code}"));
        }
        let (mut from, mut cuts) = (0, 0);
        while from < said.len() {
            let to = (from + 1 + next(chunk) as usize).min(said.len());
            let cols = (!widths.is_empty() && next(8) == 0).then(|| widths[next(widths.len() as u32) as usize]);
            for (t, p, v) in &mut both {
                seam_step(t, p, v, &said.as_bytes()[from..to]);
            }
            // Two things that a low screen cannot do as the tall one does. It
            // has no room for a line's end that is higher than itself. And a
            // cursor that a carriage return left at the start of a row keeps
            // its letter, so its new column hangs on where the line begins,
            // which may have left the low screen.
            let low = &both[0].2;
            let headless = low.cx == 0 && low.top_continues() && low.wrapped()[..low.cy].iter().all(|w| *w);
            let cols = cols.filter(|c| !headless && (c - 1 + 52usize).div_ceil(*c) <= rows[0]);
            cuts += u64::from(cols.is_some_and(|c| c != both[0].0.grid.dims().0));
            let [small, tall] = [0, 1].map(|i| {
                let (t, p, v) = &mut both[i];
                if let Some(cols) = cols {
                    t.resize(cols, rows[i]);
                    for rec in seam_resized(p, v, cols, rows[i]) {
                        t.apply(rec);
                    }
                }
                t.render(&mut cart, w, 200, &mut gs, sheet, &mut 0);
                let flow = whole_flow(t, t.painted.width, sheet, &mut gs);
                assert!(flow.iter().map(|(k, l)| (*k, l.height)).eq(t.frame.iter().map(|f| (f.0, f.2))), "the cache says what the flow is");
                shown(t, w as i32, sheet, &mut gs)
            });
            assert_eq!(both[1].0.scrollback.rows_left(), 0, "premise: the tall screen holds it all");
            if small != tall {
                let n = small.lines.iter().zip(&tall.lines).take_while(|(a, b)| a == b).count();
                let near = |s: &Shown| -> Vec<String> { s.lines.iter().skip(n.saturating_sub(3)).take(5).map(|l| alloc::format!("{l:?}")).collect() };
                let y = small.grounds.iter().zip(&tall.grounds).take_while(|(a, b)| a == b).count();
                panic!("{:?}, seed {seed}, line {n}, ground {y}: {:#?}\nwanted {:#?}\nafter {:?}", sheet.flow, near(&small), near(&tall), &said[..to]);
            }
            from = to;
        }
        (both[0].0.scrollback.rows_left(), cuts)
    }

    /// A row that leaves the screen moves nothing, whatever it is of and
    /// whatever its command did since.
    #[test]
    fn the_flow_is_the_same_whatever_has_left_the_screen() {
        for sheet in both_profiles() {
            let runs = (1..=8).map(|seed| one_flow(&sheet, seed, [2 + seed as usize, 480], (8, 1, 8), 120, &[21, 30, 40, 52]));
            let (left, cuts) = runs.fold((0, 0), |a, b| (a.0 + b.0, a.1 + b.1));
            assert!(left > 8 * 30 && cuts > 8, "premise: much has left the small screens: {left}, cut anew {cuts} times");
        }
    }

    /// The same for programs that go back up and change what they said. Not with
    /// a new width: what stands below the cursor then, a low screen drops.
    #[test]
    fn the_flow_is_the_same_when_a_program_writes_over_its_lines() {
        for sheet in both_profiles() {
            let left: u64 = (1..=6).map(|seed| one_flow(&sheet, seed, [2 + seed as usize, 480], (8, 3, 10), 120, &[]).0).sum();
            assert!(left > 6 * 30, "premise: {left}");
        }
    }

    /// The same where a zone is kept in several blocks.
    #[test]
    fn the_flow_is_the_same_across_the_cuts_of_a_long_zone() {
        for sheet in both_profiles() {
            let left: u64 = [1, 2, 130].map(|seed| one_flow(&sheet, seed, [8, 3000], (3, 2, 700), 6000, &[]).0).iter().sum();
            assert!(left > 1000, "premise: {left}");
        }
    }

    /// All that a tile keeps and shows, as text: each cell with its look and its object.
    fn all_of(t: &Tile) -> Vec<String> {
        let cells = |b: &Block, cells: &[crate::transcript::TCell]| -> String {
            let cell = |c: &crate::transcript::TCell| {
                let s = b.styles[c.style as usize];
                let o = (s.obj as usize).checked_sub(1).map(|i| &b.objs[i]);
                alloc::format!("{}{:x}.{:x}.{}.{}.{}{} ", c.ch, s.fg, s.bg, s.attrs, s.em, s.hdr, o.map_or(String::new(), |o| alloc::format!("<{} {}>", o.ty, o.refv)))
            };
            cells.iter().map(cell).collect()
        };
        let live = t.live_block();
        let mut out = Vec::new();
        for b in t.scrollback.frozen_blocks().iter().chain([t.scrollback.open_block(), &live.0]) {
            out.push(alloc::format!("{} {:?} {:?} {:?} {:?} {} {:?}", b.id, b.kind, b.exit, b.cmd, b.class(), b.late, b.badges));
            out.extend(b.items.iter().map(|i| match i {
                Item::Line(l) => alloc::format!("line {:?} {} {}", l.class, l.episode, cells(b, &l.cells)),
                Item::Table(t) => {
                    let rows: Vec<String> = t.rows.iter().map(|r| r.iter().map(|c| cells(b, c)).collect::<Vec<_>>().join("|")).collect();
                    alloc::format!("table {} {:?} {} {:?} {}", t.src, t.cols, t.hdr, t.starts, rows.join(" / "))
                }
                Item::Rule => String::from("rule"),
                Item::Pre(ls) => ls.iter().map(|l| alloc::format!("pre {} {}", l.episode, cells(b, &l.cells))).collect(),
                Item::Image { .. } => panic!("no program sends one so"),
            }));
        }
        out.push(alloc::format!("{:?}", live.1));
        out
    }

    /// The producer sends the frames of a line and then its cells. One tile has it so, and one has the
    /// screen sent before each frame, for its producer never has two in one chunk: both keep the same.
    #[test]
    fn a_lines_frames_may_come_before_its_cells() {
        let mut left = 0;
        for seed in 1..=24u32 {
            let mut rng = seed.wrapping_mul(0x9E37_79B9);
            let mut next = |k: u32| {
                rng ^= rng << 13;
                rng ^= rng >> 17;
                rng ^= rng << 5;
                (rng >> 7) % k
            };
            let rows = 3 + seed as usize % 9;
            let mut both = [(); 2].map(|_| {
                let mut v = vt::Vt::with_palette(40, rows, libhalcyon::theme::daylight_palette());
                v.set_capture_events(true);
                (daylight_tile(40, rows), kaua_term::Producer::new(&v), v)
            });
            let mut said = String::from("\x1b]1936;v1;zone;k=prompt\x1b\\$ ");
            for c in 0..6 {
                let pieces = next(14);
                said += &seam_command(&alloc::format!("cmd {c}"), &random_output(&mut next, 1 + 2 * (seed % 2), pieces));
            }
            let mut from = 0;
            while from < said.len() {
                let to = (from + 1 + next(600) as usize).min(said.len());
                let chunk = &said.as_bytes()[from..to];
                let [(t, p, v), (t2, p2, v2)] = &mut both;
                seam_step(t, p, v, chunk);
                let mut at = 0;
                while at < chunk.len() {
                    let end = chunk[at + 1..].windows(2).position(|w| w == b"\x1b]").map_or(chunk.len(), |i| at + 1 + i);
                    seam_step(t2, p2, v2, &chunk[at..end]);
                    at = end;
                }
                let (a, b) = (all_of(t), all_of(t2));
                if let Some(i) = (0..a.len().max(b.len())).find(|&i| a.get(i) != b.get(i)) {
                    panic!("seed {seed}, {i}: {:#?}\nwanted {:#?}\nafter {:?}", a.get(i), b.get(i), &said[..to]);
                }
                from = to;
            }
            left += both[0].0.scrollback.rows_left();
        }
        assert!(left > 1000, "premise: much has left the screens: {left}");
    }

    /// The lines of a tile's whole flow, as text; a badge is its own line.
    fn flow_text(t: &Tile, sheet: &Sheet, gs: &mut GlyphSource) -> Vec<String> {
        let live = t.live_block().0;
        let mut out: Vec<String> = Vec::new();
        for (key, laid) in whole_flow(t, 264, sheet, gs) {
            let b = match key {
                GRID_KEY => &live,
                u64::MAX => t.scrollback.open_block(),
                _ => t.scrollback.block_by_id(key).unwrap(),
            };
            out.extend(laid.lines.iter().map(|l| match b.items.get(l.src_item) {
                Some(Item::Line(l)) => l.cells.iter().map(|c| c.ch).collect(),
                Some(_) => panic!("not a line"),
                None => String::from("BADGE"),
            }));
        }
        out
    }

    /// `exit n` stands under what its command said: on the screen, while its
    /// rows are leaving, in the history, and for a command that said nothing.
    #[test]
    fn a_failed_commands_exit_stands_under_its_own_output() {
        let mut gs = GlyphSource::new_vendored(512);
        let mut cart = Cartoon::new();
        for (sheet, forget) in both_profiles().into_iter().flat_map(|s| [(s.clone(), false), (s, true)]) {
            let mut v = vt::Vt::new(40, 8);
            v.set_capture_events(true);
            let mut p = kaua_term::Producer::new(&v);
            let mut t = daylight_tile(40, 8);
            let failed = |line: &str, said: &str| seam_command(line, said).replace("code=0", "code=7");
            seam_step(&mut t, &mut p, &mut v, b"\x1b]1936;v1;zone;k=prompt\x1b\\$ ");
            seam_step(&mut t, &mut p, &mut v, failed("one", "a\r\n\r\n").as_bytes());
            seam_step(&mut t, &mut p, &mut v, failed("two", "").as_bytes());
            let mut want: Vec<String> = ["$ one", "a", "", "BADGE", "$ two", "BADGE", "$ "].map(String::from).to_vec();
            assert_eq!(flow_text(&t, &sheet, &mut gs), want);
            assert_eq!(t.scrollback.rows_left(), 0, "premise: all of it is on the screen");
            // Forgetting the history leaves the screen as it is.
            let blocks = t.scrollback.frozen_blocks().len();
            if forget {
                t.forget_history();
            }
            assert!(blocks > 0 && t.scrollback.frozen_blocks().is_empty() == forget, "premise");
            assert_eq!(flow_text(&t, &sheet, &mut gs), want);
            let last = seam_command("three", &(0..12).map(|i| alloc::format!("{i}\r\n")).collect::<String>());
            let (line, said) = last.split_at(last.find("0\r\n").unwrap());
            seam_step(&mut t, &mut p, &mut v, line.as_bytes());
            *want.last_mut().unwrap() = String::from("$ three");
            for (i, said) in said.split_inclusive('\n').take(12).enumerate() {
                seam_step(&mut t, &mut p, &mut v, said.as_bytes());
                t.render(&mut cart, 264, 200, &mut gs, &sheet, &mut 0);
                want.push(alloc::format!("{i}"));
                let mut seen = flow_text(&t, &sheet, &mut gs);
                assert_eq!(seen.pop().as_deref(), Some(""), "the cursor's row");
                assert_eq!(seen, want, "{} rows have left", t.scrollback.rows_left());
            }
            assert!(t.scrollback.rows_left() > 6, "premise: both have left the screen");
            // What has left the screen is forgotten with its badges.
            t.forget_history();
            assert_eq!(flow_text(&t, &sheet, &mut gs)[..], [want.split_off(want.len() - 7), vec![String::new()]].concat());
        }
    }

    /// The screen that a program erases begins a page: the badge of a command
    /// before it stays in the history, also when the page begins with a blank.
    #[test]
    fn a_badge_from_before_an_erase_stays_in_the_history() {
        let mut gs = GlyphSource::new_vendored(512);
        let sheet = crate::layout::daylight_sheet(100);
        let mut v = vt::Vt::new(40, 8);
        v.set_capture_events(true);
        let mut p = kaua_term::Producer::new(&v);
        let mut t = daylight_tile(40, 8);
        seam_step(&mut t, &mut p, &mut v, b"\x1b]1936;v1;zone;k=prompt\x1b\\$ ");
        seam_step(&mut t, &mut p, &mut v, seam_command("one", "a\r\n").replace("code=0", "code=7").as_bytes());
        seam_step(&mut t, &mut p, &mut v, seam_command("page", "\x1b[H\x1b[2J\r\nb\r\n").as_bytes());
        assert!(t.pinned, "premise");
        assert!(t.live_block().0.badges.is_empty());
        assert_eq!(flow_text(&t, &sheet, &mut gs), ["$ one", "a", "BADGE", "$ page", "", "b", "$ "]);
        // Also when its own block was forgotten before the erase.
        seam_step(&mut t, &mut p, &mut v, seam_command("two", "c\r\n").replace("code=0", "code=7").as_bytes());
        t.forget_history();
        let (open, erase) = ("\x1b]1936;v1;/zone\x1b\\\x1b]1936;v1;zone;k=output\x1b\\", "\x1b[H\x1b[2J\r\nd");
        seam_step(&mut t, &mut p, &mut v, alloc::format!("{open}{erase}").as_bytes());
        assert!(t.live_block().0.badges.is_empty());
        assert_eq!(flow_text(&t, &sheet, &mut gs), ["", "b", "$ two", "c", "BADGE", "$ ", "", "d"]);
        // The erase may come right behind the command's text, with no prompt
        // between that would leave the screen after it.
        for forget in [false, true] {
            let (mut t, mut v) = (daylight_tile(40, 8), vt::Vt::new(40, 8));
            v.set_capture_events(true);
            let mut p = kaua_term::Producer::new(&v);
            let z = |b: &str| alloc::format!("\x1b]1936;v1;{b}\x1b\\");
            seam_step(&mut t, &mut p, &mut v, (z("zone;k=output") + "a\r\n" + &z("mark;k=exit;code=7") + &z("/zone")).as_bytes());
            if forget {
                t.forget_history();
            }
            let mut cart = Cartoon::new();
            t.render(&mut cart, 264, 200, &mut gs, &sheet, &mut 0);
            seam_step(&mut t, &mut p, &mut v, (z("zone;k=output") + "\x1b[H\x1b[2J\r\nd").as_bytes());
            assert!(t.live_block().0.badges.is_empty(), "forgotten: {forget}");
            assert_eq!(flow_text(&t, &sheet, &mut gs), ["a", "BADGE", "", "d"], "forgotten: {forget}");
            t.render(&mut cart, 264, 200, &mut gs, &sheet, &mut 0);
            let flow = whole_flow(&t, t.painted.width, &sheet, &mut gs);
            assert!(flow.iter().map(|(k, l)| (*k, l.height)).eq(t.frame.iter().map(|f| (f.0, f.2))), "the paint has it too");
        }
        // Also when no row leaves with it, for its command said nothing.
        let (mut t, mut v) = (daylight_tile(40, 8), vt::Vt::new(40, 8));
        v.set_capture_events(true);
        let mut p = kaua_term::Producer::new(&v);
        let z = |b: &str| alloc::format!("\x1b]1936;v1;{b}\x1b\\");
        seam_step(&mut t, &mut p, &mut v, (z("zone;k=output") + &z("mark;k=exit;code=7") + &z("/zone") + &z("zone;k=output")).as_bytes());
        t.forget_history();
        let mut cart = Cartoon::new();
        for said in ["", "\x1b[H\x1b[2J\r\nd"] {
            seam_step(&mut t, &mut p, &mut v, said.as_bytes());
            t.render(&mut cart, 264, 200, &mut gs, &sheet, &mut 0);
            let flow = whole_flow(&t, t.painted.width, &sheet, &mut gs);
            assert!(flow.iter().map(|(k, l)| (*k, l.height)).eq(t.frame.iter().map(|f| (f.0, f.2))), "after {said:?}");
        }
        assert_eq!(flow_text(&t, &sheet, &mut gs), ["BADGE", "", "d"]);
    }

    /// The badge of a forgotten command lands with its last row in the block of
    /// the one that runs now. The next Super+K takes both.
    #[test]
    fn a_badge_goes_with_the_rows_it_landed_behind() {
        let mut gs = GlyphSource::new_vendored(512);
        for sheet in both_profiles() {
            let (mut t, mut v) = (daylight_tile(40, 6), vt::Vt::new(40, 6));
            v.set_capture_events(true);
            let mut p = kaua_term::Producer::new(&v);
            let z = |b: &str| alloc::format!("\x1b]1936;v1;{b}\x1b\\");
            let one = z("zone;k=output") + "a\r\n" + &z("mark;k=exit;code=7") + &z("/zone");
            seam_step(&mut t, &mut p, &mut v, (one + &z("zone;k=output") + "two\r\n").as_bytes());
            t.forget_history();
            seam_step(&mut t, &mut p, &mut v, (0..15).map(|i| alloc::format!("{i}\r\n")).collect::<String>().as_bytes());
            assert_eq!(t.scrollback.open_block().badges.len(), 1, "premise: it is behind the row of `one`");
            assert!(flow_text(&t, &sheet, &mut gs).contains(&String::from("BADGE")), "premise");
            t.forget_history();
            assert_eq!(flow_text(&t, &sheet, &mut gs), ["10", "11", "12", "13", "14", ""]);
        }
    }

    /// The page after an erase is laid by itself: the box at the end of the
    /// history closes there, whatever the page begins with.
    #[test]
    fn a_page_leaves_the_history_above_it_closed() {
        let mut gs = GlyphSource::new_vendored(512);
        let mut cart = Cartoon::new();
        for sheet in both_profiles() {
            let (mut t, mut v) = (daylight_tile(40, 8), vt::Vt::new(40, 8));
            v.set_capture_events(true);
            let mut p = kaua_term::Producer::new(&v);
            seam_step(&mut t, &mut p, &mut v, b"\x1b]1936;v1;zone;k=output\x1b\\a\r\nb\r\n\x1b[H\x1b[2Jc\r\n");
            t.render(&mut cart, 264, 200, &mut gs, &sheet, &mut 0);
            assert!(t.pinned && t.scrollback.rows_left() == 2, "premise");
            let alone = crate::layout::layout_block_media(t.scrollback.open_block(), t.painted.width, &sheet, &mut gs, None);
            assert_eq!(t.frame.iter().map(|f| f.2).next(), Some(alone.height));
        }
    }

    /// The outer span of a long output goes on over the lines where its zone
    /// could be cut: the freeze would end it.
    #[test]
    fn a_long_zone_is_not_cut_inside_a_span() {
        let z = |b: &str| alloc::format!("\x1b]1936;v1;{b}\x1b\\");
        for (open, close) in [("em;class=strong", "/em"), ("obj;type=path;ref=/a", "/obj")] {
            let (mut t, mut v) = (daylight_tile(40, 4), vt::Vt::new(40, 4));
            v.set_capture_events(true);
            let mut p = kaua_term::Producer::new(&v);
            let inner = if close == "/em" { z("obj;type=path;ref=/b") + "in" + &z("/obj") } else { z("em;class=strong") + "in" + &z("/em") };
            let said = z("zone;k=output") + &z(open) + &"x\r\n".repeat(600) + &inner + " out" + &z(close) + "\r\n" + &"y\r\n".repeat(300);
            seam_step(&mut t, &mut p, &mut v, said.as_bytes());
            let blocks: Vec<&Block> = t.scrollback.frozen_blocks().iter().chain([t.scrollback.open_block()]).collect();
            assert!(blocks.len() > 1, "premise: it is cut behind the span");
            let look = |ch: char| {
                let of = |b: &&Block| b.items.iter().find_map(|i| match i {
                    Item::Line(l) if l.cells.len() == 6 => l.cells.iter().find(|c| c.ch == ch).map(|c| b.styles[c.style as usize]),
                    _ => None,
                });
                blocks.iter().find_map(of).expect("the line with both")
            };
            let (within, behind) = (look('i'), look('t'));
            assert!(behind.em != 0 || behind.obj != 0, "{open}: the outer one is gone behind the inner");
            assert!(within.em != 0 && within.obj != 0, "{open}: and in it");
        }
    }

    /// Rows that land in the block of a command that has ended are charged as
    /// any others, and the colours that they bring too.
    #[test]
    fn what_lands_in_a_finished_block_is_charged() {
        let landed = |colours: u32| {
            let (mut t, mut v) = (daylight_tile(40, 30), vt::Vt::new(40, 30));
            v.set_capture_events(true);
            let mut p = kaua_term::Producer::new(&v);
            let said: String = (0..25).map(|i| alloc::format!("\x1b[38;5;{}mrow\x1b[m\r\n", 100 + i % colours)).collect();
            seam_step(&mut t, &mut p, &mut v, b"\x1b]1936;v1;zone;k=prompt\x1b\\$ ");
            seam_step(&mut t, &mut p, &mut v, seam_command("one", &said).as_bytes());
            assert_eq!(t.scrollback.rows_left(), 0, "premise: all is on the screen");
            let id = t.scrollback.frozen_blocks().back().unwrap().id;
            seam_step(&mut t, &mut p, &mut v, "z\r\n".repeat(40).as_bytes());
            assert_eq!(t.scrollback.stored_cost(), t.scrollback.summed_cost());
            let b = t.scrollback.block_by_id(id).unwrap();
            assert_eq!(b.items.len(), 25, "premise");
            (b.cost, b.styles.len())
        };
        let (one, many) = (landed(1), landed(25));
        assert_eq!(many.1 - one.1, 24, "premise");
        assert_eq!(many.0 - one.0, 24 * core::mem::size_of::<crate::transcript::Style>());
    }

    /// A zone is a document in all its blocks once it is one anywhere, from the
    /// frame on that says so.
    #[test]
    fn a_long_zone_has_one_class() {
        use crate::transcript::LineClass;
        let mut v = vt::Vt::new(40, 8);
        v.set_capture_events(true);
        let mut p = kaua_term::Producer::new(&v);
        let mut t = daylight_tile(40, 8);
        let plain: String = (0..700).map(|i| alloc::format!("{i}\r\n")).collect();
        seam_step(&mut t, &mut p, &mut v, b"\x1b]1936;v1;zone;k=output\x1b\\");
        seam_step(&mut t, &mut p, &mut v, plain.as_bytes());
        let classes = |t: &Tile| -> Vec<LineClass> {
            t.scrollback.frozen_blocks().iter().chain([t.scrollback.open_block()]).map(|b| b.class()).collect()
        };
        assert_eq!(classes(&t), [LineClass::Raw; 3], "premise: several blocks");
        let blocks = || t.scrollback.frozen_blocks().iter().chain([t.scrollback.open_block()]);
        let own = |i: &Item| matches!(i, Item::Line(l) if l.class == LineClass::Inherit);
        assert!(blocks().all(|b| b.items.iter().all(own)), "a row has the class of its zone, whichever part it landed in");
        let revs: Vec<u32> = t.scrollback.frozen_blocks().iter().map(|b| b.rev).collect();
        for frame in ["rule", "table;cols=l", "/table", "pre", "/pre"] {
            seam_step(&mut t, &mut p, &mut v, alloc::format!("\x1b]1936;v1;{frame}\x1b\\").as_bytes());
            assert_eq!(classes(&t), [LineClass::Doc; 3], "after {frame}");
        }
        let now = t.scrollback.frozen_blocks().iter().map(|b| b.rev);
        assert!(now.eq(revs.iter().map(|r| r + 1)), "each is laid again, once");
    }

    /// The empty rows between two parts of a code box are of it, also when they
    /// fill a block of their own.
    #[test]
    fn a_box_goes_on_over_a_block_of_empty_rows() {
        let mut gs = GlyphSource::new_vendored(512);
        let mut cart = Cartoon::new();
        let (mut t, mut v) = (daylight_tile(40, 4), vt::Vt::new(40, 4));
        v.set_capture_events(true);
        let mut p = kaua_term::Producer::new(&v);
        let z = |b: &str| alloc::format!("\x1b]1936;v1;{b}\x1b\\");
        let said = z("zone;k=output") + &z("pre") + "x\r\n" + &"\r\n".repeat(10_000) + "y\r\n" + &z("/pre") + "z\r\n".repeat(8).as_str();
        seam_step(&mut t, &mut p, &mut v, said.as_bytes());
        t.render(&mut cart, 264, 200, &mut gs, &both_profiles()[0], &mut 0);
        let blocks: Vec<&Block> = t.scrollback.frozen_blocks().iter().chain([t.scrollback.open_block()]).collect();
        let empty = blocks.iter().position(|b| !b.items.is_empty() && b.items.iter().all(crate::layout::blank_line));
        let empty = empty.expect("premise: a block of empty rows");
        assert!(empty > 0 && blocks[empty - 1].items.iter().any(|i| matches!(i, Item::Pre(_))), "premise");
        assert!(blocks[empty + 1].items.iter().any(|i| matches!(i, Item::Pre(_))), "premise");
        for at in [empty - 1, empty] {
            assert!(t.heights[at].lead.in_a_box(), "block {at} of {}", blocks.len());
        }
    }

    /// The structure of a command that Super+K forgot leaves the screen while
    /// the next one runs. It stays what it is, and that one's output stays plain.
    #[test]
    fn a_forgotten_commands_table_makes_no_document_of_the_next_output() {
        use crate::transcript::LineClass;
        let mut gs = GlyphSource::new_vendored(512);
        let z = |b: &str| alloc::format!("\x1b]1936;v1;{b}\x1b\\");
        let cell = |s: &str| z("cell") + s + &z("/cell");
        for sheet in both_profiles() {
            for first in [
                z("table;cols=ll") + &z("row") + &cell("bin") + "  " + &cell("dir") + &z("/row") + "\r\n" + &z("/table"),
                z("rule") + &z("em;class=strong") + "ruled" + &z("/em") + "\r\n",
                z("pre") + "code\r\n" + &z("/pre"),
            ] {
                let mut v = vt::Vt::new(40, 10);
                v.set_capture_events(true);
                let mut p = kaua_term::Producer::new(&v);
                let mut t = daylight_tile(40, 10);
                seam_step(&mut t, &mut p, &mut v, b"\x1b]1936;v1;zone;k=prompt\x1b\\$ ");
                seam_step(&mut t, &mut p, &mut v, seam_command("ls", &first).as_bytes());
                let all = seam_command("make", &(0..40).map(|i| alloc::format!("cc {i}\r\n")).collect::<String>());
                let (some, rest) = all.split_at(all.find("cc 2").unwrap());
                seam_step(&mut t, &mut p, &mut v, some.as_bytes());
                t.forget_history();
                let is = |i: &Item| matches!(i, Item::Line(_));
                assert!(t.live_block().0.items.iter().any(|i| !is(i)), "premise: the structure is on the screen");
                for said in rest.split_inclusive('\n').take(38) {
                    seam_step(&mut t, &mut p, &mut v, said.as_bytes());
                    assert_eq!(t.scrollback.open_block().class(), LineClass::Raw, "{said:?}");
                    let live = t.live_block().0;
                    let of_make = |i: &&Item| matches!(i, Item::Line(l) if l.cells.first().is_some_and(|c| c.ch == 'c'));
                    assert!(live.items.iter().filter(of_make).all(|i| matches!(i, Item::Line(l) if l.class == LineClass::Raw)));
                }
                let open = t.scrollback.open_block();
                assert!(open.items.iter().any(|i| !is(i)) && open.items.len() > 20, "premise: it landed before the output's lines");
                assert!(!whole_flow(&t, 264, &sheet, &mut gs).is_empty());
            }
        }
    }

    /// A rule that was announced before a zone began is drawn over the zone's
    /// first line and makes a document of it, on the screen and in the history.
    #[test]
    fn a_rule_from_before_a_zone_is_the_zones_own() {
        use crate::transcript::LineClass;
        let z = |b: &str| alloc::format!("\x1b]1936;v1;{b}\x1b\\");
        let (mut t, mut v) = (daylight_tile(40, 4), vt::Vt::new(40, 4));
        v.set_capture_events(true);
        let mut p = kaua_term::Producer::new(&v);
        let said = z("zone;k=output") + "one\r\n" + &z("rule") + &z("/zone") + &z("zone;k=output") + "two\r\n";
        seam_step(&mut t, &mut p, &mut v, said.as_bytes());
        for n in 0..8 {
            let live = t.live_block().0;
            let of_two = |i: &&Item| matches!(i, Item::Line(l) if l.cells.first().is_some_and(|c| c.ch == 't'));
            assert!(live.items.iter().filter(of_two).all(|i| matches!(i, Item::Line(l) if l.class == LineClass::Doc)), "{n}");
            seam_step(&mut t, &mut p, &mut v, b"two too\r\n");
        }
        let open = t.scrollback.open_block();
        assert!(open.items.iter().any(|i| matches!(i, Item::Rule)), "premise: the rule has left the screen, {} rows", t.scrollback.rows_left());
        assert_eq!(open.class(), LineClass::Doc);
    }

    /// What a key costs behind a very long output: the screen and the blocks in
    /// view, not the output.
    #[test]
    fn a_key_behind_a_long_output_lays_little() {
        let mut gs = GlyphSource::new_vendored(512);
        let mut cart = Cartoon::new();
        for sheet in both_profiles() {
            let mut v = vt::Vt::new(40, 24);
            v.set_capture_events(true);
            let mut p = kaua_term::Producer::new(&v);
            let mut t = daylight_tile(40, 24);
            let said: String = (0..10_000).map(|i| alloc::format!("{i}\r\n")).collect();
            seam_step(&mut t, &mut p, &mut v, b"\x1b]1936;v1;zone;k=prompt\x1b\\$ ");
            let all = seam_command("long", &said);
            // While it goes on, a line lays the end of the output, not all.
            let (most, rest) = all.split_at(all.find("\r\n9000\r\n").unwrap() + 2);
            seam_step(&mut t, &mut p, &mut v, most.as_bytes());
            t.render(&mut cart, 264, 600, &mut gs, &sheet, &mut 0);
            let (one, rest) = rest.split_at("9000\r\n".len());
            seam_step(&mut t, &mut p, &mut v, one.as_bytes());
            t.render(&mut cart, 264, 600, &mut gs, &sheet, &mut 0);
            assert!((1..=3 * 256).contains(&t.laid_items_last), "{} lines laid for one more", t.laid_items_last);
            seam_step(&mut t, &mut p, &mut v, rest.as_bytes());
            for _ in 0..2 {
                t.render(&mut cart, 264, 600, &mut gs, &sheet, &mut 0);
            }
            for key in ["l", "s"] {
                seam_step(&mut t, &mut p, &mut v, key.as_bytes());
                t.render(&mut cart, 264, 600, &mut gs, &sheet, &mut 0);
                assert!((1..=2 * 256).contains(&t.laid_items_last), "{} lines laid", t.laid_items_last);
            }
            // A line that lands lays its block, and the one it shows with.
            seam_step(&mut t, &mut p, &mut v, seam_command("", "one\r\n").as_bytes());
            t.render(&mut cart, 264, 600, &mut gs, &sheet, &mut 0);
            assert!((1..=3 * 256).contains(&t.laid_items_last), "{} lines laid", t.laid_items_last);
        }
    }

    /// What a picture costs behind a very long output: the blocks that it is in, and those of the
    /// one that went for it, not the output. All stands as if it had been laid anew, also where
    /// a block ends before a picture or with one, and for a reader.
    #[test]
    fn a_picture_behind_a_long_output_lays_little() {
        const SIDE: u32 = 400;
        const TWO: usize = 2 * 4 * (SIDE * SIDE) as usize;
        let z = |b: &str| alloc::format!("\x1b]1936;v1;{b}\x1b\\");
        let lines = |n: usize| (0..n).map(|i| alloc::format!("line {i}\r\n")).collect::<String>();
        let caption = |i: u128| z(&alloc::format!("obj;type=inline-image;ref={i:032x}")) + "caption" + &z("/obj") + "\r\n";
        for (n, sheet) in both_profiles().iter().enumerate() {
            let mut gs = GlyphSource::new_vendored(1024);
            let mut cart = Cartoon::new();
            let mut v = vt::Vt::with_palette(40, 8, libhalcyon::theme::daylight_palette());
            v.set_capture_events(true);
            let mut p = kaua_term::Producer::new(&v);
            let mut t = daylight_tile(40, 8);
            t.set_content_budget(2 * TWO);
            // A picture is the last of each block of 256 lines, and one the first of the next.
            let said = (0..12u128).map(|i| lines(if i == 0 { 255 } else { 254 }) + &caption(2 * i + 1) + &caption(2 * i + 2));
            seam_step(&mut t, &mut p, &mut v, (z("zone;k=prompt") + "$ " + &seam_command("view", &said.collect::<String>())).as_bytes());
            // And one in the block of a command that has not ended.
            let goes_on = seam_command("view", &(lines(20) + &caption(25) + &lines(20) + "END"));
            seam_step(&mut t, &mut p, &mut v, goes_on[..goes_on.rfind("END").unwrap()].as_bytes());
            let mut as_anew = |t: &mut Tile, at: &str| {
                let mut draw = |t: &mut Tile| {
                    t.render(&mut cart, 264, 200, &mut gs, sheet, &mut 0);
                    let t = t.reader.as_ref().map_or(&*t, |r| &r.still);
                    let stands = t.heights.iter().map(|at| (at.id, at.height, at.from.clone(), at.lead.clone(), at.to.clone())).collect::<Vec<_>>();
                    (stands, t.laid_items_last)
                };
                let (was, laid) = draw(t);
                // Under a reader the tile's own heights stay as they are, for when that ends.
                match t.reader.as_mut() {
                    Some(r) => r.still.heights.clear(),
                    None => t.heights.clear(),
                }
                let (anew, all) = draw(t);
                assert!(was == anew, "{at}: the heights are {:?}, laid anew {:?}",
                    was.iter().map(|s| s.1).collect::<Vec<_>>(), anew.iter().map(|s| s.1).collect::<Vec<_>>());
                assert!(all > 12 * 256, "premise: {at}: {all} lines in all");
                laid
            };
            for reads in [false, true] {
                as_anew(&mut t, "to begin with");
                if reads {
                    assert!(t.inspect());
                    as_anew(&mut t, "a reader");
                }
                for i in 1..=25u128 {
                    let at = alloc::format!("profile {n}, reads {reads}, picture {i}");
                    assert!(t.place_image(i, SIDE, SIDE, vec![0xFF33_6699; (SIDE * SIDE) as usize]), "premise: {at} is taken");
                    let laid = as_anew(&mut t, &at);
                    assert!(laid <= 6 * 256, "{at}: {laid} lines laid for it");
                }
                // One of the two goes when there is room for less.
                t.set_content_budget(2 * TWO - 2);
                assert!(t.media.bytes() == TWO / 2, "premise: one is left");
                let laid = as_anew(&mut t, "less room");
                assert!(laid <= 6 * 256, "profile {n}, reads {reads}: {laid} lines laid for less room");
                t.set_content_budget(2 * TWO);
            }
            // It ends with another picture than it began with, or the tile's own heights would be right unmarked.
            assert!(t.place_image(1, SIDE, SIDE, vec![0xFF33_6699; (SIDE * SIDE) as usize]));
            t.leave_inspection();
            as_anew(&mut t, "after the reader");
            assert_eq!(t.scrollback.blocks_dropped(), 0, "premise: all the history is there");
            assert!(t.scrollback.frozen_blocks().len() > 12, "premise: in blocks");
            assert!(t.scrollback.open_block().objs.len() == 1, "premise: a picture in the open one");
        }
    }

    /// The dim lines behind a title are its deck, those of the next command too. A dim caption is
    /// one of them till its picture comes: then the block BEFORE it ends in another way.
    #[test]
    fn a_picture_ends_the_deck_in_the_block_before_it() {
        let z = |b: &str| alloc::format!("\x1b]1936;v1;{b}\x1b\\");
        let dim = |s: &str| z("em;class=dim") + s + &z("/em") + "\r\n";
        let caption = z(&alloc::format!("obj;type=inline-image;ref={:032x}", 1)) + "caption" + &z("/obj");
        let title = z("hdr;level=1;class=title") + "Title" + &z("/hdr") + "\r\n";
        for (n, sheet) in both_profiles().iter().enumerate() {
            let mut gs = GlyphSource::new_vendored(1024);
            let mut cart = Cartoon::new();
            let mut v = vt::Vt::with_palette(40, 8, libhalcyon::theme::daylight_palette());
            v.set_capture_events(true);
            let mut p = kaua_term::Producer::new(&v);
            let mut t = daylight_tile(40, 8);
            let zones = [title.clone() + &dim("a deck"), dim(&caption), "line\r\n".repeat(20)];
            let said = zones.map(|s| z("zone;k=output") + &s + &z("/zone")).concat();
            seam_step(&mut t, &mut p, &mut v, said.as_bytes());
            let mut stands = |t: &mut Tile| {
                t.render(&mut cart, 264, 200, &mut gs, sheet, &mut 0);
                t.heights.iter().map(|at| (at.id, at.height, at.lead.clone(), at.to.clone())).collect::<Vec<_>>()
            };
            let before = stands(&mut t);
            assert!(t.place_image(1, 64, 60, vec![0xFF33_6699; 64 * 60]));
            let was = stands(&mut t);
            t.lay_anew();
            let anew = stands(&mut t);
            assert!(was == anew, "profile {n}: the heights are {:?}, laid anew {:?}",
                was.iter().map(|s| s.1).collect::<Vec<_>>(), anew.iter().map(|s| s.1).collect::<Vec<_>>());
            let other = before.iter().zip(&anew).filter(|(b, a)| b.2 != a.2).count();
            assert_eq!(other, 1, "premise: profile {n}: one block ends in another way");
        }
    }

    /// Between a picture that comes or goes and the next frame a click is on what was painted. The
    /// block that it is in cannot be laid as it was any more, every other one can.
    #[test]
    fn a_click_before_a_picture_is_painted_is_not_on_it() {
        for (n, sheet) in both_profiles().iter().enumerate() {
            let mut gs = GlyphSource::new_vendored(1024);
            let mut cart = Cartoon::new();
            let mut t = tall_things(sheet, true);
            t.render(&mut cart, 264, 200, &mut gs, sheet, &mut 0);
            let all = t.media.bytes();
            t.set_content_budget(2 * all - 2);
            assert!(t.media.bytes() < all && t.media.contains(2) && !t.media.contains(1), "premise: the first is gone");
            let mut not_laid = 0;
            for &(key, _, tall) in t.frame.iter().filter(|f| f.0 != GRID_KEY) {
                match t.lay_painted(t.block_painted(key).unwrap(), sheet, &mut gs, View::NONE, None) {
                    Some(laid) => assert_eq!(laid.height, tall, "profile {n}, block {key}"),
                    None => not_laid += 1,
                }
            }
            assert!(t.frame.len() > 7 && not_laid == 1, "profile {n}: {not_laid} of {} blocks", t.frame.len());
        }
    }

    /// A click is on what was painted: every block is laid again as it was,
    /// at the width inside the indicator's lane, and the open block in one
    /// flow with the tail.
    #[test]
    fn a_block_is_laid_again_as_it_was_painted() {
        let (w, h) = (264usize, 200usize);
        for (n, sheet) in both_profiles().into_iter().enumerate() {
            let mut gs = GlyphSource::new_vendored(1024);
            let mut cart = Cartoon::new();
            let (mut lane_matters, mut flow_matters, mut open) = (0, 0, 0);
            for long in 24..=44 {
                let mut v = vt::Vt::new(44, 14);
                v.set_capture_events(true);
                let mut p = kaua_term::Producer::new(&v);
                let mut t = daylight_tile(44, 14);
                let said = alloc::format!("{}\r\nshort\r\n", "x".repeat(long));
                seam_step(&mut t, &mut p, &mut v, b"\x1b]1936;v1;zone;k=prompt\x1b\\$ ");
                for i in 0..6 {
                    seam_step(&mut t, &mut p, &mut v, seam_command(&alloc::format!("cmd {i}"), &said).as_bytes());
                }
                let last = seam_command("the last", &said.repeat(12));
                seam_step(&mut t, &mut p, &mut v, last[..last.rfind("short").unwrap()].as_bytes());
                let mut su = 0;
                for up in [0, 150, 600] {
                    su = up;
                    t.render(&mut cart, w, h, &mut gs, &sheet, &mut su);
                    for &(key, _, tall) in t.frame.iter().filter(|f| f.0 != GRID_KEY) {
                        let i = t.block_painted(key).unwrap();
                        let laid = t.lay_painted(i, &sheet, &mut gs, View::ALL, None).unwrap();
                        assert_eq!(laid.height, tall, "profile {n}, {long} characters, {up} up, block {key}");
                        let b = if i == usize::MAX { t.scrollback.open_block() } else { &t.scrollback.frozen_blocks()[i] };
                        assert_eq!(b.id, if key == u64::MAX { t.painted.open } else { key });
                        let whole = layout_block_media(b, w as i32, &sheet, &mut gs, None).height;
                        let alone = layout_block_media(b, t.painted.width, &sheet, &mut gs, None).height;
                        lane_matters += (whole != alone) as i32;
                        flow_matters += (alone != tall) as i32;
                        open += (i == usize::MAX) as i32;
                    }
                }
                assert!(su > 0, "premise: there is history to scroll to");
            }
            assert!(open > 0 && flow_matters > 0, "premise: {open} {flow_matters}");
            assert_eq!(lane_matters > 0, n == 1, "premise: only one profile has a lane");
        }
    }

    /// What a program writes over the screen between a paint and the click on it,
    /// in place or on its other screen, is not what was clicked.
    #[test]
    fn a_click_is_on_the_picture_and_not_on_what_replaced_it() {
        let sheet = crate::layout::daylight_sheet(100);
        let mut gs = GlyphSource::new_vendored(1024);
        let mut cart = Cartoon::new();
        let (w, h) = (400usize, 300usize);
        let z = |b: &str| alloc::format!("\x1b]1936;v1;{b}\x1b\\");
        let list = |pids: [&str; 2]| pids.map(|p| z(&alloc::format!("obj;type=pid;ref={p}")) + p + &z("/obj") + "\r\n").concat();
        let (alt, back) = ("\x1b[?1049h\x1b[H\r\n", "\x1b[?1049l");
        for (first, then) in [
            ("", String::from("\x1b[2A") + &list(["200", "300"])),
            ("", String::from("\x1b[?2026h\x1b[2A") + &list(["200", "300"])),
            ("", String::from(alt) + &list(["900", "901"])),
            (alt, String::from("\x1b[H\r\n") + &list(["900", "901"])),
            (alt, String::from(back)),
        ] {
            let mut v = vt::Vt::new(40, 8);
            v.set_capture_events(true);
            let mut p = kaua_term::Producer::new(&v);
            let mut t = daylight_tile(40, 8);
            seam_step(&mut t, &mut p, &mut v, (z("zone;k=output") + &list(["1", "2"]) + first + &list(["100", "200"])).as_bytes());
            t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0);
            let clicks = |t: &Tile| -> Vec<(Rect, String)> {
                let at = |y: i32| {
                    let (_, by) = t.hit(y).filter(|h| h.0 == GRID_KEY)?;
                    t.grid_click(20, y - by).map(|(q, (_, f))| (q, String::from(f)))
                };
                (0..h as i32).filter_map(at).collect()
            };
            let was = clicks(&t);
            let grid: Vec<char> = t.grid.cells().iter().map(|c| c.ch).collect();
            // A command chosen for something in an app would be typed into the app.
            let want: &[&str] = if first.is_empty() { &["1", "2", "100", "200"] } else { &[] };
            let mut names: Vec<&str> = was.iter().map(|c| c.1.as_str()).collect();
            names.dedup();
            assert_eq!(names, want, "{first:?}");
            seam_step(&mut t, &mut p, &mut v, then.as_bytes());
            assert!(t.grid.cells().iter().map(|c| c.ch).ne(grid), "premise: the screen is another one");
            assert_eq!(clicks(&t), was, "{first:?}, then {then:?}");
        }
    }

    /// A run in the history that goes over several lines is one, whichever of
    /// them is pressed.
    #[test]
    fn a_click_finds_all_of_its_run() {
        let z = |b: &str| alloc::format!("\x1b]1936;v1;{b}\x1b\\");
        let name = "/long".repeat(24);
        for sheet in both_profiles() {
            let mut gs = GlyphSource::new_vendored(1024);
            let mut cart = Cartoon::new();
            let mut v = vt::Vt::with_palette(160, 3, libhalcyon::theme::daylight_palette());
            v.set_capture_events(true);
            let mut p = kaua_term::Producer::new(&v);
            let mut t = daylight_tile(160, 3);
            let said = z("zone;k=output") + "see " + &z(&alloc::format!("obj;type=path;ref={name}")) + &name + &z("/obj") + " there\r\n" + &"more\r\n".repeat(4);
            seam_step(&mut t, &mut p, &mut v, said.as_bytes());
            t.render(&mut cart, 264, 300, &mut gs, &sheet, &mut 0);
            let &(key, top, _) = t.frame.first().unwrap();
            let laid = t.lay_painted(t.block_painted(key).unwrap(), &sheet, &mut gs, View::ALL, None).unwrap();
            let lines: Vec<_> = laid.lines.iter().filter(|l| l.segs.iter().any(|s| s.obj != 0)).collect();
            assert!(key != GRID_KEY && lines.len() >= 3, "premise: a run of {} lines in the history", lines.len());
            let (x, y, w, h) = crate::menu::run_rect(&laid, lines[0].src_item, lines[0].src_row, lines[0].segs.iter().find(|s| s.obj != 0).unwrap().obj).unwrap();
            assert!(h > lines[0].h * 2, "premise: its rectangle is of all its lines");
            for l in lines {
                let at = l.segs.iter().find(|s| s.obj != 0).unwrap().x + 2;
                assert_eq!(t.object_at(at, top + l.y + l.h / 2, &sheet, &mut gs), Some(((x, top + y, w, h), "path".into(), name.as_str().into())));
            }
        }
    }

    /// A row that lands in a table after the paint may be wider than those on
    /// the picture, and the columns move at the next paint, not at the click.
    #[test]
    fn a_click_on_a_table_is_on_the_columns_that_were_painted() {
        let z = |b: &str| alloc::format!("\x1b]1936;v1;{b}\x1b\\");
        let cell = |ty: &str, s: &str| z("cell") + &z(&alloc::format!("obj;type={ty};ref={s}")) + s + &z("/obj") + &z("/cell");
        let rows = |name: &str, ids: core::ops::Range<i32>| -> String {
            let row = |i: i32| z("row") + &z("cell") + name + &z("/cell") + "  " + &cell("pid", &alloc::format!("{i}")) + "  "
                + &cell("path", &alloc::format!("/proc/{i}/exe")) + &z("/row") + "\r\n";
            ids.map(row).collect()
        };
        let (w, h) = (420usize, 300usize);
        for sheet in both_profiles() {
            let mut gs = GlyphSource::new_vendored(1024);
            let mut cart = Cartoon::new();
            let mut v = vt::Vt::with_palette(60, 6, libhalcyon::theme::daylight_palette());
            v.set_capture_events(true);
            let mut p = kaua_term::Producer::new(&v);
            let mut t = daylight_tile(60, 6);
            // Its first rows are cut off by a line of no cell, and have columns of their own.
            let first = rows("a-long-name", 90..92) + "between\r\n" + &rows("sh", 100..140);
            seam_step(&mut t, &mut p, &mut v, (z("zone;k=output") + &z("table;cols=lll") + &first).as_bytes());
            let mut su = 200;
            t.render(&mut cart, w, h, &mut gs, &sheet, &mut su);
            let places = |l: &LaidBlock| l.lines.iter().map(|l| (l.y, l.segs.iter().map(|s| s.x).collect::<Vec<_>>())).collect::<Vec<_>>();
            let mut parts = BTreeSet::new();
            for (key, laid) in whole_flow(&t, t.painted.width, &sheet, &mut gs).iter().filter(|f| f.0 != GRID_KEY) {
                let again = t.lay_painted(t.block_painted(*key).unwrap(), &sheet, &mut gs, View::ALL, None).unwrap();
                assert_eq!(places(&again), places(laid), "it is laid again as it was");
                parts.extend(laid.lines.iter().filter(|l| l.src_row != usize::MAX).map(|l| (l.src_item, l.segs.iter().map(|s| s.x).max())));
            }
            assert!(parts.len() == 2 && parts.iter().map(|p| p.1).collect::<BTreeSet<_>>().len() == 2, "premise: two parts, each with its columns: {parts:?}");
            let found = |t: &mut Tile, gs: &mut GlyphSource| -> Vec<Option<(Rect, String)>> {
                let points = (0..h as i32).step_by(29).flat_map(|y| (0..w as i32).step_by(6).map(move |x| (x, y)));
                points.map(|(x, y)| t.object_at(x, y, &sheet, gs).map(|(r, _, o)| (r, String::from(&*o)))).collect()
            };
            let lefts = |found: &[Option<(Rect, String)>]| found.iter().flatten().map(|f| f.0.0).collect::<BTreeSet<_>>();
            let was = found(&mut t, &mut gs);
            assert!(was.iter().flatten().count() > 100 && lefts(&was).len() == 2, "premise: two columns of objects");
            let left = t.scrollback.rows_left();
            seam_step(&mut t, &mut p, &mut v, rows("halcyond", 140..150).as_bytes());
            assert_eq!(t.scrollback.rows_left(), left + 10, "premise: ten rows left the grid");
            assert_eq!(found(&mut t, &mut gs), was);
            t.render(&mut cart, w, h, &mut gs, &sheet, &mut su);
            assert_ne!(lefts(&found(&mut t, &mut gs)), lefts(&was), "premise: the columns are others now");
        }
    }

    /// Lines may land between a paint and the click on it. The click finds what
    /// was under it, wherever that is by now, or nothing.
    #[test]
    fn a_click_finds_what_was_painted_after_lines_have_landed() {
        let sheet = crate::layout::daylight_sheet(100);
        let mut gs = GlyphSource::new_vendored(1024);
        let mut cart = Cartoon::new();
        let (w, h) = (400usize, 300usize);
        let mut v = vt::Vt::new(40, 8);
        v.set_capture_events(true);
        let mut p = kaua_term::Producer::new(&v);
        let mut t = daylight_tile(40, 8);
        let obj = |i: i32| alloc::format!("\x1b]1936;v1;obj;type=path;ref=/f{i}\x1b\\/f{i}\x1b]1936;v1;/obj\x1b\\\r\n");
        let files: String = (0..12).map(obj).collect();
        seam_step(&mut t, &mut p, &mut v, b"\x1b]1936;v1;zone;k=prompt\x1b\\$ ");
        let all = seam_command("found", &files);
        let end = all.find("/f11").unwrap();
        let end = end + all[end..].find('\n').unwrap() + 1;
        seam_step(&mut t, &mut p, &mut v, all[..end].as_bytes());
        t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0);
        let tail = t.frame.iter().find(|f| f.0 == GRID_KEY).unwrap().1;
        let under = |t: &Tile, y: i32| t.grid_click(24, y - tail).map(|(q, (_, f))| {
            assert!((q.1..q.1 + q.3).contains(&(y - tail)), "its place is the one pressed");
            String::from(f)
        });
        let ys: Vec<i32> = (tail..h as i32).filter(|&y| under(&t, y).is_some()).collect();
        let was: Vec<_> = ys.iter().map(|&y| under(&t, y)).collect();
        assert!(was.first().unwrap().as_deref() == Some("/f5") && was.last().unwrap().as_deref() == Some("/f11"), "premise: {was:?}");
        let left = t.scrollback.rows_left();
        seam_step(&mut t, &mut p, &mut v, b"more\r\nand more\r\n");
        assert_eq!(t.scrollback.rows_left(), left + 2, "premise: two rows left the grid");
        for (&y, was) in ys.iter().zip(&was) {
            assert_eq!(&under(&t, y), was, "at {y}");
        }
        // The block that was open then has ended since: it is still the one.
        let id = t.scrollback.open_block().id;
        seam_step(&mut t, &mut p, &mut v, all[end..].as_bytes());
        assert_ne!(t.scrollback.open_block().id, id, "premise: another block is open");
        let i = t.block_painted(u64::MAX).unwrap();
        assert_eq!(t.scrollback.frozen_blocks()[i].id, id);
        assert_eq!(t.block_painted(id), Some(i));
        // The grid cut anew, and not painted: the picture still says what was
        // under the pointer.
        t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0);
        let tail = t.frame.iter().find(|f| f.0 == GRID_KEY).unwrap().1;
        let picture = |t: &Tile| (tail..h as i32).map(|y| t.grid_click(24, y - tail).map(|(q, (_, f))| (q, String::from(f)))).collect::<Vec<_>>();
        let was = picture(&t);
        assert!(was.iter().any(|p| p.is_some()), "premise");
        t.resize(50, 8);
        assert_eq!(picture(&t), was);
        t.resize(2, 8);
        assert_eq!(picture(&t), was, "a column that the grid has no more");
    }

    /// The transcript remembers where the last thousand lines went. More than
    /// that may come between two paints.
    #[test]
    fn a_row_that_left_the_screen_long_ago_is_found_again() {
        let mut gs = GlyphSource::new_vendored(512);
        let mut cart = Cartoon::new();
        for sheet in both_profiles() {
            let (w, h) = (264usize, 100usize);
            let mut v = vt::Vt::new(40, 14);
            v.set_capture_events(true);
            let mut p = kaua_term::Producer::new(&v);
            let mut t = daylight_tile(40, 14);
            let lines = |from: i32, to: i32| (from..to).map(|i| alloc::format!("line {i}\r\n")).collect::<String>();
            seam_step(&mut t, &mut p, &mut v, lines(0, 30).as_bytes());
            let mut su = 20;
            t.render(&mut cart, w, h, &mut gs, &sheet, &mut su);
            assert!(matches!(t.held.unwrap().at, Place::Row { .. }), "premise: a row of the screen");
            let was = pieces_seen(&t, (w, h), &sheet, &mut gs).swap_remove(0);
            for i in 0..30 {
                seam_step(&mut t, &mut p, &mut v, lines(30 + i * 100, 130 + i * 100).as_bytes());
            }
            t.render(&mut cart, w, h, &mut gs, &sheet, &mut su);
            assert_eq!(pieces_seen(&t, (w, h), &sheet, &mut gs).swap_remove(0), was);
        }
    }

    /// What is above the first line may be laid anew at any time: at another
    /// width or scale, without a picture whose pixels were dropped, with a
    /// failed command's badge that came late.
    #[test]
    fn a_view_finds_its_line_when_the_history_is_laid_anew() {
        let mut gs = GlyphSource::new_vendored(1024);
        let mut cart = Cartoon::new();
        for sheet in both_profiles() {
            let (w, h) = (600usize, 200usize);
            let mut t = daylight_tile(100, 4);
            let row = |s: String| s.chars().map(cell).collect::<Vec<_>>();
            t.apply(osc(1, "zone;k=output"));
            t.apply(osc(2, &alloc::format!("obj;type=inline-image;ref={:032x}", 0xau128)));
            t.apply(scrolled(&t, vec![false], vec!["pic".chars().map(|c| Cell { span: 2, ..cell(c) }).collect()]));
            t.apply(osc(3, "/obj"));
            assert!(t.place_image(0xa, 40, 90, vec![0xFF00FF00; 3600]));
            for i in 0..60 {
                let rows = vec![row(alloc::format!("line {i} {}", "word ".repeat(12)))];
                t.apply(scrolled(&t, vec![false], rows));
            }
            let mut su = 0;
            t.render(&mut cart, w, h, &mut gs, &sheet, &mut su);
            su = 400;
            t.render(&mut cart, w, h, &mut gs, &sheet, &mut su);
            let first = |t: &Tile, w: usize, gs: &mut GlyphSource| pieces_seen(t, (w, h), &sheet, gs).swap_remove(0);
            let was = first(&t, w, &mut gs);
            assert!(was.1.starts_with("line ") && was.0 <= 0, "premise: {was:?}");
            // The picture goes, and comes again.
            let mut heights = Vec::new();
            for there in [false, true] {
                if there {
                    assert!(t.place_image(0xa, 40, 90, vec![0xFF00FF00; 3600]));
                } else {
                    t.media.retain(|_| false);
                    t.invalidate_heights();
                }
                heights.push(t.render(&mut cart, w, h, &mut gs, &sheet, &mut su));
                assert_eq!(first(&t, w, &mut gs), was, "the picture is there: {there}");
            }
            assert!(heights[1] > heights[0] + 50, "premise: the picture is high");
            // Half as wide: every line has more pieces, and the same one is
            // the first.
            let content = t.render(&mut cart, w / 2, h, &mut gs, &sheet, &mut su);
            let now = first(&t, w / 2, &mut gs);
            assert_eq!((&now.1, now.2), (&was.1, was.2));
            assert!(content > heights[1] * 3 / 2, "premise: the history is longer");
            t.render(&mut cart, w, h, &mut gs, &sheet, &mut su);
            assert_eq!(first(&t, w, &mut gs).1, was.1);
        }
    }

    /// With the history forgotten, the open block counts its lines from the
    /// beginning again: a view held by one of the old goes to the oldest row
    /// there is.
    #[test]
    fn a_view_does_not_take_a_new_line_for_a_forgotten_one() {
        let mut gs = GlyphSource::new_vendored(512);
        let mut cart = Cartoon::new();
        let sheet = crate::layout::daylight_sheet(100);
        let (w, h) = (264usize, 100usize);
        let mut t = daylight_tile(40, 4);
        let say = |t: &mut Tile, n: usize| t.apply(scrolled(&t, vec![false; n], vec![vec![cell('m')]; n]));
        say(&mut t, 60);
        let mut su = 300;
        t.render(&mut cart, w, h, &mut gs, &sheet, &mut su);
        assert!(matches!(t.held.unwrap().at, Place::Line(l) if l.item > 10), "premise");
        t.forget_history();
        say(&mut t, 90);
        let content = t.render(&mut cart, w, h, &mut gs, &sheet, &mut su);
        assert_eq!(su, content - h as i32, "the oldest row");
        // The wheel goes on from there, also when that row is gone by the next frame.
        t.forget_history();
        say(&mut t, 80);
        su -= 42;
        let content = t.render(&mut cart, w, h, &mut gs, &sheet, &mut su);
        assert_eq!(su, content - h as i32 - 42, "a step down from the oldest row");
    }

    /// The exact content height by the OLD method (every block laid out).
    fn full_height(t: &Tile, w: usize, gs: &mut GlyphSource, sheet: &Sheet) -> i32 {
        let flow = whole_flow(t, w as i32, sheet, gs);
        flow.iter().fold(sheet.pad_top + sheet.pad_bottom, |y, (_, laid)| y + laid.height)
    }

    #[test]
    fn render_lays_out_only_the_blocks_in_view_once_the_heights_are_cached() {
        // B2-F1: a render's layout transient must be O(view), not O(history).
        let mut gs = GlyphSource::new_vendored(512);
        let sheet = crate::layout::daylight_sheet(100);
        let (cw, ch, _) = gs.mono_cell();
        let mut t = history_tile(20, 4, 1000);
        push_history(&mut t, 200, 3, 'h');
        assert_eq!(t.scrollback.frozen_blocks().len(), 200);
        let mut cart = Cartoon::new();
        let (w, h) = ((20 * cw) as usize, (4 * ch) as usize);

        // Cold: every block is laid out ONCE for its height (and the blocks in
        // view again, plus the live screen's).
        let cold = t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0);
        assert!(
            t.laid_last >= 200,
            "cold render fills the cache ({})",
            t.laid_last
        );
        assert_eq!(
            cold,
            full_height(&t, w, &mut gs, &sheet),
            "content height is exact"
        );

        // Warm: only the live screen's block and the (at most two) blocks that
        // touch a 4-row view are laid out -- not the 200 in history.
        let warm = t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0);
        assert_eq!(warm, cold);
        assert!(
            t.laid_last <= 4,
            "warm render laid out {} blocks for a 4-row view",
            t.laid_last
        );
        // The transient in LINES: the in-view blocks (3 lines each) plus the
        // live screen's -- never the 600 lines of history.
        assert!(
            t.laid_lines_last <= 12,
            "warm render laid out {} lines for a 4-row view",
            t.laid_lines_last
        );

        // Scrolled to the very top: the window follows the scroll -- still a
        // handful of blocks, never the whole history.
        let mut su = i32::MAX;
        let top = t.render(&mut cart, w, h, &mut gs, &sheet, &mut su);
        assert_eq!(top, cold);
        assert!(
            (0..i32::MAX).contains(&su),
            "the clamped scroll offset is written back: {}",
            su
        );
        assert!(
            (1..=6).contains(&t.laid_last),
            "top-of-history render laid out {} blocks",
            t.laid_last
        );
        assert!(
            cart.ops.iter().any(|o| matches!(o, Op::Glyphs { .. })),
            "the oldest history renders at the top"
        );

        // New history since the last render: only the NEW frozen blocks join
        // the cache (plus the view's blocks).
        push_history(&mut t, 3, 3, 'j');
        let grown = t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0);
        assert!(grown > cold);
        assert!(
            t.laid_last <= 3 + 4,
            "incremental cache fill laid out {}",
            t.laid_last
        );
        assert_eq!(grown, full_height(&t, w, &mut gs, &sheet));
    }

    /// Of a run of empty rows one is looked at, whatever its length: a history
    /// of nothing else costs a paint a few steps for each block.
    #[test]
    fn a_history_of_empty_lines_is_not_walked_at_each_paint() {
        let (mut t, mut v) = (daylight_tile(40, 4), vt::Vt::new(40, 4));
        v.set_capture_events(true);
        let mut p = kaua_term::Producer::new(&v);
        let (sheet, mut gs, mut cart) = (&both_profiles()[0], GlyphSource::new_vendored(64), Cartoon::new());
        seam_step(&mut t, &mut p, &mut v, "\r\n".repeat(35_000).as_bytes());
        for _ in 0..2 {
            t.render(&mut cart, 264, 100, &mut gs, sheet, &mut 0);
        }
        let blocks = t.heights.len();
        assert!(blocks >= 4 && t.heights.iter().filter(|at| at.empty).count() >= 4, "premise: {blocks} blocks");
        assert!(t.walked_last <= blocks * (1 + 4), "{} rows looked at for {blocks} blocks", t.walked_last);
    }

    /// With every new block of a full history the oldest one goes. What is left
    /// stays as it was laid.
    #[test]
    fn an_eviction_lays_nothing_again() {
        let mut gs = GlyphSource::new_vendored(512);
        let mut cart = Cartoon::new();
        for sheet in both_profiles() {
            let mut t = history_tile(20, 4, 50);
            push_history(&mut t, 60, 3, 'a');
            t.render(&mut cart, 264, 80, &mut gs, &sheet, &mut 0);
            assert!(t.laid_last >= 50, "premise: {} blocks laid", t.laid_last);
            for _ in 0..3 {
                push_history(&mut t, 1, 3, 'b');
                let got = t.render(&mut cart, 264, 80, &mut gs, &sheet, &mut 0);
                assert_eq!(t.scrollback.frozen_blocks().len(), 50, "premise: one has gone");
                assert!(t.laid_last <= 7, "{} blocks laid", t.laid_last);
                assert_eq!(got, full_height(&t, 264, &mut gs, &sheet));
            }
        }
    }

    /// The places of a history count for no budget, and it has a thousand
    /// commands at most.
    #[test]
    fn the_places_of_a_full_history_are_held_in_little() {
        let mut gs = GlyphSource::new_vendored(512);
        let mut cart = Cartoon::new();
        for sheet in both_profiles() {
            let full = || {
                let mut t = history_tile(20, 4, 1000);
                push_history(&mut t, 1000, 1, 'a');
                t
            };
            // The letters and the list of what is painted are the session's.
            full().render(&mut cart, 264, 80, &mut gs, &sheet, &mut 0);
            let mut t = full();
            let ((), most, held) = crate::short::peak(|| {
                t.render(&mut cart, 264, 80, &mut gs, &sheet, &mut 0);
            });
            assert!(t.heights.len() > 1000, "premise: all of it is placed");
            assert!(held <= 220 << 10 && most <= 380 << 10, "{held} bytes are held, {most} for a moment");
            for up in [0, 5000] {
                push_history(&mut t, 1, 1, 'a');
                let ((), most, _) = crate::short::peak(|| {
                    t.render(&mut cart, 264, 80, &mut gs, &sheet, &mut { up });
                });
                assert!(most <= 40 << 10, "{most} bytes for the next frame, {up} px up");
            }
        }
    }

    #[test]
    fn height_cache_follows_eviction_and_width_changes() {
        let mut gs = GlyphSource::new_vendored(512);
        let sheet = crate::layout::daylight_sheet(100);
        let (cw, ch, _) = gs.mono_cell();
        // At most 5 frozen blocks: pushing 12 evicts 7 at the front.
        let mut t = history_tile(20, 4, 5);
        push_history(&mut t, 4, 2, 'a');
        let mut cart = Cartoon::new();
        let (w, h) = ((20 * cw) as usize, (4 * ch) as usize);
        let _ = t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0);
        assert_eq!(t.heights.len(), 4 + 1);
        push_history(&mut t, 8, 2, 'b');
        assert_eq!(
            t.scrollback.frozen_blocks().len(),
            5,
            "the block cap evicted"
        );
        let got = t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0);
        assert_eq!(t.heights.len(), 5 + 1);
        let ids: Vec<u64> = t.scrollback.frozen_blocks().iter().map(|b| b.id).collect();
        let cached: Vec<u64> = t.heights.iter().take(5).map(|at| at.id).collect();
        assert_eq!(cached, ids, "the cache is aligned to the frozen deque");
        assert_eq!(got, full_height(&t, w, &mut gs, &sheet));

        // A different width invalidates every cached height (a reflow).
        let w2 = (30 * cw) as usize;
        let narrow = t.render(&mut cart, w2, h, &mut gs, &sheet, &mut 0);
        assert!(
            t.laid_last >= 5,
            "a new width re-lays every block ({})",
            t.laid_last
        );
        assert_eq!(narrow, full_height(&t, w2, &mut gs, &sheet));
        assert_eq!(t.heights_width, w2 as i32);
    }

    #[test]
    fn a_floating_exit_mark_re_lays_the_frozen_block_it_lands_on() {
        // The one post-freeze mutation: an exit mark arriving right AFTER its
        // output zone closed lands on the last FROZEN block (the floating
        // order the transcript tolerates). A non-zero code adds the badge
        // line, so a height cached before it would misplace every block below.
        let mut gs = GlyphSource::new_vendored(512);
        let sheet = crate::layout::daylight_sheet(100);
        let (cw, ch, _) = gs.mono_cell();
        let mut t = history_tile(20, 4, 1000);
        t.apply(Record::Control(Control::Osc1936Raw {
            serial: 1,
            frame: b"\x1b]1936;v1;zone;k=output\x1b\\".to_vec(),
        }));
        let row = |ch: char, span: u32| vec![Cell { span, ..cell(ch) }];
        t.apply(scrolled(&t, vec![false, false], vec![row('a', 1), row('b', 1)]));
        t.apply(Record::Control(Control::Osc1936Raw {
            serial: 2,
            frame: b"\x1b]1936;v1;/zone\x1b\\".to_vec(),
        }));
        assert_eq!(t.scrollback.frozen_blocks().len(), 1);
        let mut cart = Cartoon::new();
        let (w, h) = ((20 * cw) as usize, (4 * ch) as usize);
        t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0);
        assert_eq!(t.heights.len(), 1 + 1);
        assert_eq!(t.heights[0].badge, None);
        let before = t.heights[0].height;
        // the floating exit mark: the open block is an empty Foreign one, so
        // the code lands on the frozen output block
        t.apply(Record::Control(Control::Osc1936Raw {
            serial: 3,
            frame: b"\x1b]1936;v1;mark;k=exit;code=2\x1b\\".to_vec(),
        }));
        assert_eq!(t.scrollback.frozen_blocks()[0].exit, Some(2));
        // The screen shows a line that was written since: the badge is history.
        t.apply(Record::CellDiff {
            changed: vec![(0, 0, row('c', 3)[0])],
            cursor: (0, 1, true),
            wrapped: vec![],
            top_continues: false,
        });
        let after = t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0);
        assert_eq!(t.heights[0].badge, Some(2), "the cache re-keyed on the exit");
        assert!(
            t.heights[0].height > before,
            "the badge line grew the block ({} > {before})",
            t.heights[0].height
        );
        assert_eq!(after, full_height(&t, w, &mut gs, &sheet));
    }

    /// The objects of a block's line: the text of each, its type and its ref.
    fn row_objs(b: &Block, item: usize) -> Vec<String> {
        let Some(Item::Line(l)) = b.items.get(item) else {
            panic!("a line")
        };
        let mut out: Vec<(u16, String)> = Vec::new();
        for c in &l.cells {
            let o = b.styles[c.style as usize].obj;
            match out.last_mut() {
                Some((k, text)) if *k == o => text.push(c.ch),
                _ => out.push((o, String::from(c.ch))),
            }
        }
        out.into_iter()
            .filter(|(o, _)| *o != 0)
            .map(|(o, text)| {
                let obj = &b.objs[o as usize - 1];
                alloc::format!("{text} -> {} {}", obj.ty, obj.refv)
            })
            .collect()
    }

    #[test]
    fn grid_cells_carry_their_obj_runs_and_scroll_them_into_the_landing_block() {
        // H-4d: a cell stamped with a frame's serial resolves to the span
        // state after that frame -- an obj run on the LIVE GRID (the virtual
        // trailing block), keyed by its start column; when the row scrolls
        // off into a LATER block than the obj's, the obj is copied into the
        // landing block so the row's run resolves there too.
        let cs = |ch: char, span: u32| Cell {
            ch,
            fg: 0xFFFFFF,
            bg: 0,
            attrs: 0,
            span,
        };
        let mut t = daylight_tile(8, 2);
        // Content before the obj, so the zone cut below freezes a block.
        t.apply(scrolled(&t, vec![false], vec![vec![cs('p', 0), cs('q', 0)]]));
        let b0 = t.scrollback.open_block().id;
        t.apply(Record::Control(Control::Osc1936Raw {
            serial: 1,
            frame: b"\x1b]1936;v1;obj;type=path;ref=/bin\x1b\\".to_vec(),
        }));
        assert_eq!(
            t.spans.get(1),
            Some(SpanTag {
                block: b0,
                obj: 1,
                em: 0,
                hdr: 0
            })
        );
        t.apply(Record::CellDiff {
            changed: vec![(0, 0, cs('b', 1)), (0, 1, cs('i', 1)), (0, 2, cs('n', 1))],
            cursor: (0, 3, true),
            wrapped: vec![],
            top_continues: false,
        });
        t.apply(Record::Control(Control::Osc1936Raw {
            serial: 2,
            frame: b"\x1b]1936;v1;/obj\x1b\\".to_vec(),
        }));
        t.apply(Record::CellDiff {
            changed: vec![(0, 4, cs('x', 2))],
            cursor: (0, 5, true),
            wrapped: vec![],
            top_continues: false,
        });
        let bin = ["bin -> path /bin"];
        assert_eq!(row_objs(&t.live_block().0, 0), bin, "the object is on its cells and on no other");

        // A zone-open freezes b0; the row then scrolls off into b0, its own
        // zone's block, and names the object there.
        t.apply(Record::Control(Control::Osc1936Raw {
            serial: 3,
            frame: b"\x1b]1936;v1;zone;k=prompt\x1b\\".to_vec(),
        }));
        assert_ne!(t.scrollback.open_block().id, b0, "the zone cut froze b0");
        t.apply(scrolled(&t, vec![false], vec![vec![
                cs('b', 1),
                cs('i', 1),
                cs('n', 1),
                cs(' ', 0),
                cs('x', 2),
            ]]));
        assert_eq!(t.scrollback.frozen_blocks()[0].id, b0);
        assert_eq!(row_objs(&t.scrollback.frozen_blocks()[0], 1), bin);
        assert_eq!(t.scrollback.frozen_blocks()[0].objs.len(), 1, "nothing is copied");
        assert!(t.scrollback.open_block().items.is_empty() && t.scrollback.open_block().objs.is_empty());
        // Once b0 is no more than its objects, the row lands in the block that
        // is there, and its object is copied into it.
        t.scrollback.forget(&t.spans.named());
        let row = vec![cs('b', 1), cs('i', 1), cs('n', 1)];
        t.apply(scrolled(&t, vec![false], vec![row]));
        assert_eq!(row_objs(t.scrollback.open_block(), 0), bin);
        assert_eq!(t.scrollback.open_block().objs.len(), 1);
        assert_eq!(t.scrollback.objs().filter(|&(_, r)| r == "/bin").count(), 2, "b0 keeps its own");
    }

    #[test]
    fn grid_click_inverts_a_proportional_click_to_the_run() {
        // PL-4b-ii-b: after a proportional render, a click on the live tail
        // inverts through the CACHED layout (not the mono cell grid) to the
        // right grid run, and the run's display rect is its real x-extent.
        let cs = |ch: char, span: u32| Cell {
            ch,
            fg: 0xFFFFFF,
            bg: 0,
            attrs: 0,
            span,
        };
        let mut gs = GlyphSource::new_vendored(512);
        let sheet = crate::layout::daylight_sheet(100);
        let mut t = daylight_tile(16, 4);
        // An obj run "bin" on grid row 0 (cols 0..3, serial 1), then a plain
        // 'x' at col 4 (serial 2, obj closed) -- the mono test's shape.
        t.apply(osc(1, "obj;type=path;ref=/bin"));
        t.apply(Record::CellDiff {
            changed: vec![(0, 0, cs('b', 1)), (0, 1, cs('i', 1)), (0, 2, cs('n', 1))],
            cursor: (0, 3, true),
            wrapped: vec![],
            top_continues: false,
        });
        t.apply(osc(2, "/obj"));
        t.apply(Record::CellDiff {
            changed: vec![(0, 4, cs('x', 2))],
            cursor: (0, 5, true),
            wrapped: vec![],
            top_continues: false,
        });
        assert_eq!(t.grid_click(3, 3), None, "nothing was painted");
        // Render populates the proportional cache (live_laid Some).
        let mut cart = Cartoon::new();
        let (w, h) = (16 * 8, 4 * 20);
        t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0);

        // Every point of the run's rect inverts to it, and no other does.
        let mut hits = Vec::new();
        for (x, y) in (0..h as i32).flat_map(|y| (0..w as i32).map(move |x| (x, y))) {
            if let Some((rect, to)) = t.grid_click(x, y) {
                assert_eq!(to, ("path", "/bin"), "at {x} {y}");
                hits.push((x, y, rect));
            }
        }
        let (rx, ry, rw, rh) = hits.first().expect("the run is on the screen").2;
        assert!(rw > 0 && rh > 0, "a non-empty proportional rect: {rw}x{rh}");
        assert_eq!(hits.len() as i32, rw * rh);
        assert!(hits.iter().all(|&(x, y, r)| r == (rx, ry, rw, rh) && (rx..rx + rw).contains(&x) && (ry..ry + rh).contains(&y)));

        // An app's frame has nothing to click.
        t.apply(Record::Mode(ScreenMode::AltScreen));
        repaint_unchanged(&mut t);
        t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0);
        assert_eq!((t.hit(5), t.grid_click(5, 5)), (None, None));
    }

    #[test]
    fn render_blank_daylight_grid_skips_bg_rects() {
        // A blank Daylight grid: every cell's bg == the sheet ground, so no bg
        // Rect is emitted (only the Clear) -- the paint_grid ground-skip. The
        // cursor beam is one Rect, so exactly one Rect total (the cursor).
        let mut gs = GlyphSource::new_vendored(512);
        let sheet = crate::layout::daylight_sheet(100);
        let (cw, ch, _) = gs.mono_cell();
        let mut t = daylight_tile(8, 2);
        t.apply(Record::Mode(ScreenMode::AltScreen)); // grid only, no scrollback flow
        repaint_unchanged(&mut t);
        let mut cart = Cartoon::new();
        let (w, h) = ((8 * cw) as usize, (2 * ch) as usize);
        t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0);
        let rects = cart
            .ops
            .iter()
            .filter(|o| matches!(o, Op::Rect { .. }))
            .count();
        assert_eq!(rects, 1, "only the cursor beam Rect (blank cells skip bg)");
    }

    // --- the composition-round audit F1: a click on a rebuilt structure ---
    //
    // In cells mode every row of one rebuilt table (every line of one pre)
    // shares an ITEM; the provenance must carry the ROW, and the laid runs
    // their SOURCE columns, or the inverse names the structure's first row
    // for every click on it (`ps`: a click on row N's pid opened row 0's; a
    // `kill` from that menu killed the wrong process).

    fn cs(ch: char, span: u32) -> Cell {
        Cell {
            ch,
            fg: 0xFFFFFF,
            bg: 0,
            attrs: 0,
            span,
        }
    }

    fn frame(t: &mut Tile, serial: u32, body: &[u8]) {
        let mut f = Vec::new();
        f.extend_from_slice(b"\x1b]1936;v1;");
        f.extend_from_slice(body);
        f.extend_from_slice(b"\x1b\\");
        t.apply(Record::Control(Control::Osc1936Raw { serial, frame: f }));
    }

    fn write(t: &mut Tile, cells: Vec<(u16, u16, Cell)>, cur: (u16, u16)) {
        t.apply(Record::CellDiff {
            changed: cells,
            cursor: (cur.0, cur.1, true),
            wrapped: vec![],
            top_continues: false,
        });
    }

    /// A `ps`-shaped Beacon table on the LIVE grid: two rows, an obj (pid)
    /// cell in column 0 of each. A click on row 1's pid opens row 1's
    /// object; row 1's run rect is row 1's laid line.
    #[test]
    fn live_grid_table_click_hits_the_clicked_row() {
        let mut gs = GlyphSource::new_vendored(512);
        let sheet = crate::layout::daylight_sheet(100);
        let mut t = Tile::new(40, 4, libhalcyon::theme::daylight_palette());
        frame(&mut t, 1, b"zone;k=output");
        frame(&mut t, 2, b"table;cols=lr;hdr=0");
        frame(&mut t, 3, b"row");
        frame(&mut t, 4, b"cell");
        frame(&mut t, 5, b"obj;type=pid;ref=100");
        write(&mut t, vec![(0, 0, cs('1', 5)), (0, 1, cs('0', 5)), (0, 2, cs('0', 5))], (0, 3));
        frame(&mut t, 6, b"/obj");
        frame(&mut t, 7, b"/cell");
        write(&mut t, vec![(0, 3, cs(' ', 7)), (0, 4, cs(' ', 7))], (0, 5));
        frame(&mut t, 8, b"cell");
        write(&mut t, vec![(0, 5, cs('u', 8)), (0, 6, cs('t', 8))], (0, 7));
        frame(&mut t, 9, b"/cell");
        frame(&mut t, 10, b"/row");
        frame(&mut t, 11, b"row");
        frame(&mut t, 12, b"cell");
        frame(&mut t, 13, b"obj;type=pid;ref=200");
        write(&mut t, vec![(1, 0, cs('2', 13)), (1, 1, cs('0', 13)), (1, 2, cs('0', 13))], (1, 3));
        frame(&mut t, 14, b"/obj");
        frame(&mut t, 15, b"/cell");
        write(&mut t, vec![(1, 3, cs(' ', 15)), (1, 4, cs(' ', 15))], (1, 5));
        frame(&mut t, 16, b"cell");
        write(&mut t, vec![(1, 5, cs('s', 16)), (1, 6, cs('h', 16))], (1, 7));
        frame(&mut t, 17, b"/cell");
        frame(&mut t, 18, b"/row");
        frame(&mut t, 19, b"/table");
        write(&mut t, vec![], (2, 0));

        let mut cart = Cartoon::new();
        let (_, ch, _) = gs.mono_cell();
        let (w, h) = (320usize, (4 * ch) as usize);
        t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0);

        // The live block IS a rebuilt table, both rows on one item.
        let (lb, prov) = t.scrollback.live_block(
            t.grid.cells(),
            40,
            t.grid.content_rows(),
            t.grid.wrapped(),
            &t.spans,
        false,
        );
        assert!(matches!(lb.items[0], Item::Table(_)), "the live grid rebuilt the table");
        assert_eq!((prov[0].0, prov[0].1), (0, 0));
        assert_eq!((prov[1].0, prov[1].1), (0, 1), "the same item, the next ROW");
        let laid = crate::layout::layout_block(&lb, w as i32, &sheet, &mut gs);
        let row1 = laid.lines.iter().find(|l| l.src_row == 1).expect("row 1 laid");
        let pid_seg = row1.segs.iter().find(|s| s.obj != 0).expect("row 1's pid seg");
        assert_eq!(pid_seg.src_col, 0, "the pid cell starts at grid column 0");
        let sh_seg = row1.segs.iter().find(|s| s.obj == 0).expect("row 1's second cell");
        assert_eq!(sh_seg.src_col, 5, "the second cell starts at its grid column");
        let (x, y) = ((pid_seg.x + pid_seg.x_end) / 2, row1.y + row1.h / 2);

        // The click on row 1's pid glyphs.
        let hit = t.grid_click(x, y);
        let obj = hit.map(|((_, y, ..), (a, b))| (y, a, b));
        assert_eq!(
            obj,
            Some((row1.y, "pid", "200")),
            "a click on row 1's pid opens row 1's object (hit {:?})",
            hit
        );
        // And row 0's is on its own line.
        let row0 = laid.lines.iter().find(|l| l.src_row == 0 && l.segs.iter().any(|s| s.obj != 0)).expect("row 0 laid");
        let hit = t.grid_click(x, row0.y + row0.h / 2).map(|((_, y, ..), (a, b))| (y, a, b));
        assert_eq!(hit, Some((row0.y, "pid", "100")));
    }

    /// A code block with a blank line inside it is ONE pre on the live grid:
    /// the blank row was never written, so it carries no tag of its own.
    #[test]
    fn a_blank_line_inside_a_pre_stays_inside_it_on_the_live_grid() {
        // A blank line inside a `pre` is a grid row no cell was written to: it
        // carries no tag, so the rebuild splits the block around it. The parts
        // carry the pre's episode, and layout lays them in ONE island, the
        // blank row an empty row of it. The control, one variable away: two
        // `pre`s with a blank row between are two islands. The grids hold no
        // row past the content: a blank row outside a block names no zone and
        // lays as raw output, an island of its own under the legacy sheet.
        let mut gs = GlyphSource::new_vendored(512);
        let sheet = crate::layout::daylight_sheet(100);
        let lay = |t: &Tile, gs: &mut GlyphSource| {
            let (lb, _) = t.scrollback.live_block(
                t.grid.cells(),
                20,
                t.grid.content_rows(),
                t.grid.wrapped(),
                &t.spans,
                false,
            );
            let shape: Vec<(char, usize, u32)> = lb
                .items
                .iter()
                .map(|i| match i {
                    Item::Pre(l) => ('p', l.len(), l[0].episode),
                    Item::Line(l) => ('l', l.cells.len(), l.episode),
                    _ => ('?', 0, 0),
                })
                .collect();
            (shape, crate::layout::layout_block(&lb, 400, &sheet, gs))
        };
        let mut t = Tile::new(20, 3, libhalcyon::theme::daylight_palette());
        frame(&mut t, 1, b"zone;k=output");
        frame(&mut t, 2, b"pre");
        write(&mut t, vec![(0, 0, cs('a', 2)), (0, 1, cs('b', 2))], (1, 0));
        write(&mut t, vec![], (2, 0));
        write(&mut t, vec![(2, 0, cs('c', 2)), (2, 1, cs('d', 2))], (2, 2));
        frame(&mut t, 3, b"/pre");
        let (shape, laid) = lay(&t, &mut gs);
        assert_eq!(shape[..3], [('p', 1, 2), ('l', 0, 0), ('p', 1, 2)], "{:?}", shape);
        let grounds: Vec<_> = laid.rects.iter().filter(|r| r.color == sheet.ground_pre).collect();
        assert_eq!(grounds.len(), 1, "one island: {:?}", grounds.len());
        let g = grounds[0];
        for item in 0..3 {
            let l = laid.lines.iter().find(|l| l.src_item == item).expect("each row lays");
            assert!(l.y >= g.y && l.y + l.h <= g.y + g.h as i32, "row {} inside the island", item);
        }

        let mut t = Tile::new(20, 3, libhalcyon::theme::daylight_palette());
        frame(&mut t, 1, b"zone;k=output");
        frame(&mut t, 2, b"pre");
        write(&mut t, vec![(0, 0, cs('a', 2)), (0, 1, cs('b', 2))], (1, 0));
        frame(&mut t, 3, b"/pre");
        write(&mut t, vec![], (2, 0));
        frame(&mut t, 4, b"pre");
        write(&mut t, vec![(2, 0, cs('c', 4)), (2, 1, cs('d', 4))], (2, 2));
        frame(&mut t, 5, b"/pre");
        let (shape, laid) = lay(&t, &mut gs);
        assert_eq!(shape[..3], [('p', 1, 2), ('l', 0, 0), ('p', 1, 4)], "{:?}", shape);
        // The island each row lies in (the blank row between them names no
        // zone and lays as raw output, whose ground the legacy sheet shares).
        let island = |item: usize| {
            let l = laid.lines.iter().find(|l| l.src_item == item).expect("the row lays");
            laid.rects
                .iter()
                .find(|r| r.color == sheet.ground_pre && l.y >= r.y && l.y + l.h <= r.y + r.h as i32)
                .map(|r| (r.y, r.h))
                .expect("the row lies in an island")
        };
        assert_ne!(island(0), island(2), "two pres, two islands");
        assert!(island(1) != island(0) && island(1) != island(2), "the blank row is in neither");

        // Two pres on adjacent rows, no blank row between: two items, two
        // islands, though each row's line would join the pre item before it.
        let mut t = Tile::new(20, 2, libhalcyon::theme::daylight_palette());
        frame(&mut t, 1, b"zone;k=output");
        frame(&mut t, 2, b"pre");
        write(&mut t, vec![(0, 0, cs('a', 2)), (0, 1, cs('b', 2))], (1, 0));
        frame(&mut t, 3, b"/pre");
        frame(&mut t, 4, b"pre");
        write(&mut t, vec![(1, 0, cs('c', 4)), (1, 1, cs('d', 4))], (1, 2));
        frame(&mut t, 5, b"/pre");
        let (shape, laid) = lay(&t, &mut gs);
        assert_eq!(shape[..2], [('p', 1, 2), ('p', 1, 4)], "{:?}", shape);
        let grounds = laid.rects.iter().filter(|r| r.color == sheet.ground_pre).count();
        assert_eq!(grounds, 2, "two islands");
    }

    /// An `aside` on the live grid (HALCYON-VISUAL 8.4): its cells carry
    /// TAG_ASIDE on the hdr byte, a blank row between two of its lines is its
    /// paragraph break, and layout draws one frame of four `rule` hairlines
    /// around them, with no ground, the lines inset past the hairline and the
    /// padding. An aside after a blank row is a frame of its own.
    #[test]
    fn an_aside_on_the_live_grid_is_one_frame() {
        let mut gs = GlyphSource::new_vendored(512);
        let sheet = crate::layout::daylight_sheet(100);
        let mut t = Tile::new(20, 5, libhalcyon::theme::daylight_palette());
        frame(&mut t, 1, b"zone;k=output");
        frame(&mut t, 2, b"aside");
        write(&mut t, vec![(0, 0, cs('o', 2)), (0, 1, cs('n', 2)), (0, 2, cs('e', 2))], (1, 0));
        write(&mut t, vec![], (2, 0));
        write(&mut t, vec![(2, 0, cs('t', 2)), (2, 1, cs('w', 2)), (2, 2, cs('o', 2))], (3, 0));
        frame(&mut t, 3, b"/aside");
        write(&mut t, vec![], (4, 0));
        frame(&mut t, 4, b"aside");
        write(&mut t, vec![(4, 0, cs('x', 4))], (4, 1));
        frame(&mut t, 5, b"/aside");
        let tag = t.spans.get(2).expect("the aside's tag");
        assert_eq!(tag.hdr & crate::transcript::TAG_ASIDE, crate::transcript::TAG_ASIDE);
        assert_eq!(crate::transcript::tag_style_hdr(tag.hdr), 0, "a style keeps no structure bit");
        let (lb, _) = t.scrollback.live_block(
            t.grid.cells(),
            20,
            t.grid.content_rows(),
            t.grid.wrapped(),
            &t.spans,
            false,
        );
        let episodes: Vec<u32> = lb
            .items
            .iter()
            .map(|i| match i {
                Item::Line(l) => l.episode,
                _ => u32::MAX,
            })
            .collect();
        assert_eq!(episodes[..5], [2, 0, 2, 0, 4], "{:?}", episodes);
        let laid = crate::layout::layout_block(&lb, 400, &sheet, &mut gs);
        let hair: Vec<_> = laid.rects.iter().filter(|r| r.color == sheet.rule).collect();
        assert_eq!(hair.len(), 8, "two frames of four hairlines");
        assert!(hair.iter().all(|r| r.w as i32 == sheet.hairline || r.h as i32 == sheet.hairline));
        let (top, bottom) = (hair[0], hair[1]);
        // The blank row between the two asides is in neither: it names no
        // zone, so it lays as raw output. Inside a frame there is no ground.
        assert!(
            !laid.rects.iter().any(|r| r.color == sheet.ground_pre && r.y >= top.y && r.y < bottom.y),
            "no ground"
        );
        let inset = sheet.pad_x + sheet.hairline + sheet.pre_pad_x;
        for item in [0, 2] {
            let l = laid.lines.iter().find(|l| l.src_item == item).expect("a line of the first frame");
            assert!(l.y > top.y && l.y + l.h < bottom.y, "item {} inside the first frame", item);
            assert_eq!(l.segs[0].x, inset, "item {} inset past the hairline and padding", item);
        }
        let x = laid.lines.iter().find(|l| l.src_item == 4).expect("the second aside");
        assert!(x.y > bottom.y, "the second aside is below the first frame");
    }

    /// An aside's rows keep its episode when they scroll off: the history
    /// names them by the aside's open serial (the block registry), the blank
    /// row between two of them lands as a plain empty line, and layout
    /// bridges it, so the history lays ONE frame. The row still on the grid
    /// carries the same episode in the live block.
    #[test]
    fn an_aside_s_rows_keep_their_episode_when_they_scroll_off() {
        let mut gs = GlyphSource::new_vendored(512);
        let sheet = crate::layout::daylight_sheet(100);
        let mut t = Tile::new(20, 2, libhalcyon::theme::daylight_palette());
        // A row as the producer ships it: the full width, the unwritten
        // columns blank and untagged.
        let row = |s: &str, span: u32| {
            let mut r: Vec<Cell> = s.chars().map(|c| cs(c, span)).collect();
            r.resize(20, cs(' ', 0));
            r
        };
        frame(&mut t, 1, b"zone;k=output");
        frame(&mut t, 2, b"aside");
        write(&mut t, vec![(0, 0, cs('x', 2))], (0, 1));
        frame(&mut t, 3, b"/aside");
        t.apply(scrolled(&t, vec![false; 3], vec![row("one", 2), row("", 0), row("two", 2)]));
        let b = t.scrollback.open_block();
        let shape: Vec<(usize, u32)> = b
            .items
            .iter()
            .map(|i| match i {
                Item::Line(l) => (l.cells.len(), l.episode),
                _ => (usize::MAX, u32::MAX),
            })
            .collect();
        assert_eq!(shape, [(3, 2), (0, 0), (3, 2)], "{:?}", shape);
        let laid = crate::layout::layout_block(b, 400, &sheet, &mut gs);
        let hair: Vec<_> = laid.rects.iter().filter(|r| r.color == sheet.rule).collect();
        assert_eq!(hair.len(), 4, "one frame across the blank row");
        for item in 0..3 {
            let l = laid.lines.iter().find(|l| l.src_item == item).expect("each row lays");
            assert!(l.y > hair[0].y && l.y + l.h < hair[1].y, "row {} inside the frame", item);
        }
        let (lb, _) = t.scrollback.live_block(
            t.grid.cells(),
            20,
            t.grid.content_rows(),
            t.grid.wrapped(),
            &t.spans,
            false,
        );
        match lb.items.first() {
            Some(Item::Line(l)) => assert_eq!((l.cells.len(), l.episode), (1, 2)),
            other => panic!("the grid's row: {:?}", other.map(|_| ())),
        }
    }

    /// A rule that ends what a command says stands above the prompt: the blanks
    /// between the two are no line.
    #[test]
    fn a_rule_at_the_end_of_the_output_outlives_the_blanks_before_the_prompt() {
        let mut v = vt::Vt::new(20, 4);
        v.set_capture_events(true);
        let mut p = kaua_term::Producer::new(&v);
        let mut t = Tile::new(20, 4, libhalcyon::theme::daylight_palette());
        seam_step(&mut t, &mut p, &mut v, b"\r\x1b[J$ ");
        let said = seam_command("cat f", "text\r\n\x1b]1936;v1;rule\x1b\\");
        seam_step(&mut t, &mut p, &mut v, said.as_bytes());
        let (lb, _) = t.scrollback.live_block(
            t.grid.cells(),
            20,
            t.grid.content_rows(),
            t.grid.wrapped(),
            &t.spans,
            false,
        );
        let shape: Vec<String> = lb
            .items
            .iter()
            .map(|it| match it {
                Item::Line(l) => l.cells.iter().map(|c| c.ch).collect(),
                Item::Rule => String::from("---"),
                _ => String::from("?"),
            })
            .collect();
        assert_eq!(shape, ["$ cat f", "text", "---", "$ "]);
    }

    /// The `la` shape: a `pre` box on the live grid with an obj path per
    /// row. A click on row 1's path opens row 1's object.
    #[test]
    fn live_grid_pre_click_hits_the_clicked_row() {
        let mut gs = GlyphSource::new_vendored(512);
        let sheet = crate::layout::daylight_sheet(100);
        let mut t = Tile::new(40, 4, libhalcyon::theme::daylight_palette());
        frame(&mut t, 1, b"pre");
        write(&mut t, vec![(0, 0, cs('|', 1)), (0, 1, cs(' ', 1))], (0, 2));
        frame(&mut t, 2, b"obj;type=path;ref=/aa");
        write(&mut t, vec![(0, 2, cs('a', 2)), (0, 3, cs('a', 2))], (0, 4));
        frame(&mut t, 3, b"/obj");
        write(&mut t, vec![(0, 4, cs(' ', 3)), (0, 5, cs('|', 3))], (0, 6));
        write(&mut t, vec![(1, 0, cs('|', 3)), (1, 1, cs(' ', 3))], (1, 2));
        frame(&mut t, 4, b"obj;type=path;ref=/bb");
        write(&mut t, vec![(1, 2, cs('b', 4)), (1, 3, cs('b', 4))], (1, 4));
        frame(&mut t, 5, b"/obj");
        write(&mut t, vec![(1, 4, cs(' ', 5)), (1, 5, cs('|', 5))], (1, 6));
        frame(&mut t, 6, b"/pre");
        write(&mut t, vec![], (2, 0));

        let mut cart = Cartoon::new();
        let (_, ch, _) = gs.mono_cell();
        let (w, h) = (320usize, (4 * ch) as usize);
        t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0);
        let (lb, prov) = t.scrollback.live_block(
            t.grid.cells(),
            40,
            t.grid.content_rows(),
            t.grid.wrapped(),
            &t.spans,
        false,
        );
        assert!(matches!(lb.items[0], Item::Pre(_)), "the live grid rebuilt the pre");
        assert_eq!(prov[1].0, prov[0].0, "both grid rows map to the ONE pre item");
        assert_eq!((prov[0].1, prov[1].1), (0, 1), "each names its pre line");
        let laid = crate::layout::layout_block(&lb, w as i32, &sheet, &mut gs);
        let pre_lines: Vec<&crate::layout::LaidLine> =
            laid.lines.iter().filter(|l| l.src_item == 0).collect();
        assert_eq!(pre_lines.len(), 2);
        assert_eq!((pre_lines[0].src_row, pre_lines[1].src_row), (0, 1), "pre lines carry their row");
        let row1 = pre_lines[1];
        let seg = row1.segs.iter().find(|s| s.obj != 0).expect("row 1's obj seg");
        let (x, y) = ((seg.x + seg.x_end) / 2, row1.y + row1.h / 2);
        let hit = t.grid_click(x, y);
        let obj = hit.map(|((_, y, ..), (a, b))| (y, a, b));
        assert_eq!(
            obj,
            Some((row1.y, "path", "/bb")),
            "a click on row 1's path opens /bb (hit {:?})",
            hit
        );
    }

    /// A command may hold others (a shell in the shell). Its exit stands under
    /// the last text of its own, whether that is on the screen or has left it;
    /// a mark with nothing written before it completes the block before it, also
    /// when empty lines have moved that block's text or pushed it out.
    #[test]
    fn the_exit_of_a_command_that_held_another_stands_under_its_last_line() {
        let z = |b: &str| alloc::format!("\x1b]1936;v1;{b}\x1b\\");
        let inner = z("zone;k=output") + "inner\r\n" + &z("/zone");
        for (last, want) in [("outer\r\n", &["inner", "outer", "BADGE"][..]), ("", &["inner", "BADGE"]), ("\r\n\r\n\r\n", &["inner", "BADGE"])] {
            for rows in [2usize, 3, 12] {
                let (mut t, mut v) = (daylight_tile(40, rows), vt::Vt::new(40, rows));
                v.set_capture_events(true);
                let mut p = kaua_term::Producer::new(&v);
                let mut gs = GlyphSource::new_vendored(512);
                let mut seen = |t: &Tile| -> Vec<String> {
                    let flow = flow_text(t, &both_profiles()[0], &mut gs);
                    flow.iter().map(|l| l.trim()).filter(|l| !l.is_empty()).map(String::from).collect()
                };
                // The mark may come long after the text before it was painted.
                for said in [z("zone;k=output") + &inner, String::from(last)] {
                    seam_step(&mut t, &mut p, &mut v, said.as_bytes());
                }
                seam_step(&mut t, &mut p, &mut v, z("mark;k=exit;code=7").as_bytes());
                assert_eq!(seen(&t), want, "{rows} rows, {last:?}");
                // What is written next is of the block that the mark is on, or
                // comes after the block that it completed.
                seam_step(&mut t, &mut p, &mut v, (String::from("later\r\n") + &z("/zone")).as_bytes());
                let want = if last.trim().is_empty() { &["inner", "BADGE", "later"][..] } else { &["inner", "outer", "later", "BADGE"] };
                assert_eq!(seen(&t), want, "{rows} rows, {last:?}, text after it");
            }
        }
    }

    /// A zone has one exit, the last that was marked, and it stands under the
    /// zone's end, also when a tile keeps the zone in several blocks.
    #[test]
    fn a_zone_of_several_blocks_has_one_exit_at_its_end() {
        let z = |b: &str| alloc::format!("\x1b]1936;v1;{b}\x1b\\");
        for code in [0, 7] {
            let (mut t, mut v) = (daylight_tile(40, 4), vt::Vt::new(40, 4));
            v.set_capture_events(true);
            let mut p = kaua_term::Producer::new(&v);
            let said = z("zone;k=output") + &"a\r\n".repeat(100) + &z("mark;k=exit;code=3") + &"b\r\n".repeat(400)
                + &z(&alloc::format!("mark;k=exit;code={code}")) + &z("/zone") + &z("zone;k=prompt") + "$ ";
            for part in said.as_bytes().chunks(100) {
                seam_step(&mut t, &mut p, &mut v, part);
            }
            assert!(t.scrollback.frozen_blocks().iter().filter(|b| b.items.len() > 1).count() > 1, "premise: several blocks");
            let flow = flow_text(&t, &both_profiles()[0], &mut GlyphSource::new_vendored(512));
            let badges: Vec<usize> = (0..flow.len()).filter(|&i| flow[i] == "BADGE").collect();
            assert_eq!(badges, if code == 0 { vec![] } else { vec![500] }, "exit {code}");
        }
    }

    /// The cap on the history's blocks is one on its commands: one long output
    /// takes the place of one, not of as many as it is kept in.
    #[test]
    fn a_long_output_pushes_out_no_more_than_a_short_one() {
        let mut t = history_tile(40, 4, 8);
        let mut v = vt::Vt::new(40, 4);
        v.set_capture_events(true);
        let mut p = kaua_term::Producer::new(&v);
        let mut said = String::from("\x1b]1936;v1;zone;k=prompt\x1b\\$ ");
        for (i, n) in [1usize, 256 * 12, 1, 1].into_iter().enumerate() {
            said += &seam_command(&alloc::format!("cmd {i}"), &alloc::format!("said {i}\r\n").repeat(n));
        }
        for part in said.as_bytes().chunks(1000) {
            seam_step(&mut t, &mut p, &mut v, part);
        }
        let blocks = t.scrollback.frozen_blocks();
        let parts = blocks.iter().filter(|b| b.continuation).count();
        assert!(parts >= 11, "premise: {parts} parts");
        assert_eq!(blocks.len() - parts, 8, "eight zones: four commands and their prompts");
        assert!(matches!(&blocks[0].items[0], Item::Line(l) if l.cells.iter().map(|c| c.ch).collect::<String>() == "$ cmd 0"));
        // One more, and the oldest goes.
        seam_step(&mut t, &mut p, &mut v, seam_command("cmd 4", "said 4\r\n").as_bytes());
        let blocks = t.scrollback.frozen_blocks();
        assert_eq!(blocks.iter().filter(|b| !b.continuation).count(), 8);
        t.forget_history();
        seam_step(&mut t, &mut p, &mut v, seam_command("cmd 5", "said 5\r\n").as_bytes());
        assert!(t.scrollback.frozen_blocks().len() >= 2, "the count begins anew after a forget");
    }

    /// A row without a letter has no tag and lands behind the row before it, in
    /// a block that may be frozen. The caps and the budget hold there too.
    #[test]
    fn a_command_that_says_only_empty_lines_stays_within_the_budget() {
        let (mut t, mut v) = (daylight_tile(40, 8), vt::Vt::with_palette(40, 8, libhalcyon::theme::daylight_palette()));
        t.scrollback.set_max_cost(4 << 20);
        v.set_capture_events(true);
        let mut p = kaua_term::Producer::new(&v);
        // The history is full when it begins.
        let full = alloc::format!("{}\r\n", "long ".repeat(7)).repeat(14_000);
        seam_step(&mut t, &mut p, &mut v, seam_command("fill", &full).as_bytes());
        assert!(t.scrollback.rows_dropped() > 0, "premise: full");
        seam_step(&mut t, &mut p, &mut v, b"\x1b]1936;v1;zone;k=prompt\x1b\\$ yes ''\r\n\x1b]1936;v1;/zone\x1b\\\x1b]1936;v1;zone;k=output\x1b\\");
        let blank = "\r\n".repeat(1000);
        for _ in 0..60 {
            seam_step(&mut t, &mut p, &mut v, blank.as_bytes());
            let blocks = t.scrollback.frozen_blocks();
            let most = blocks.iter().map(|b| b.items.len()).max().unwrap_or(0);
            assert!(most <= DEFAULT_MAX_LINES_PER_BLOCK, "a block of {most} lines");
            let cost: usize = blocks.iter().map(|b| b.cost).sum();
            assert!(cost <= 4 << 20, "{cost} bytes");
        }
        assert!(t.scrollback.rows_dropped() > 10_000, "premise: more than the budget holds");
        // What it says at last is behind its empty lines, and the next prompt behind that.
        seam_step(&mut t, &mut p, &mut v, b"done\r\n\x1b]1936;v1;/zone\x1b\\\x1b]1936;v1;zone;k=prompt\x1b\\$ \r\n\r\n\r\n\r\n\r\n\r\n\r\n\r\n\r\n");
        let lines: Vec<String> = t
            .scrollback
            .frozen_blocks()
            .iter()
            .chain([t.scrollback.open_block()])
            .flat_map(|b| b.items.iter())
            .filter_map(|it| match it {
                Item::Line(l) if !l.cells.is_empty() => Some(l.cells.iter().map(|c| c.ch).collect()),
                _ => None,
            })
            .collect();
        assert_eq!(lines[lines.len() - 2..], ["done", "$ "], "{lines:?}");
    }

    /// A cell's tag is known for as long as its frame is among the last that
    /// came. A program that writes a screen of text and then frames that say
    /// nothing makes rows without a tag, as many and as long as it likes.
    #[test]
    fn a_program_whose_rows_have_lost_their_tags_stays_within_the_budget() {
        let z = |b: &str| alloc::format!("\x1b]1936;v1;{b}\x1b\\");
        let (cols, rows) = (212usize, 52usize);
        for frames in [1, 8200] {
            let (mut t, mut v) = (daylight_tile(cols, rows), vt::Vt::with_palette(cols, rows, libhalcyon::theme::daylight_palette()));
            t.scrollback.set_max_cost(1 << 20);
            v.set_capture_events(true);
            let mut p = kaua_term::Producer::new(&v);
            let start = z("zone;k=prompt") + "$ prog\r\n" + &z("/zone") + &z("zone;k=output");
            seam_step(&mut t, &mut p, &mut v, start.as_bytes());
            let screen = "x".repeat(cols * rows - 1) + &z("/em").repeat(frames) + "\r\n";
            for _ in 0..20 {
                seam_step(&mut t, &mut p, &mut v, screen.as_bytes());
                let costs: Vec<usize> = t.scrollback.frozen_blocks().iter().map(|b| b.cost).collect();
                let most = costs.iter().max().copied().unwrap_or(0);
                assert!(most <= (1 << 20) / 8 + (40 << 10), "a block of {most} bytes");
                assert!(costs.iter().sum::<usize>() <= 1 << 20, "{costs:?}");
            }
            assert!(t.scrollback.rows_dropped() > 0, "premise: more than the budget holds");
            let lost = t.grid.cells().iter().filter(|c| c.ch == 'x' && t.spans.get(c.span).is_none()).count();
            assert_eq!(lost > 0, frames > 1, "premise: the letters on the screen have no tag");
        }
    }

    /// A piece that is never cut (a `pre`, a table) may end a little below the
    /// block's cap with its last rows still on the screen, and empty lines may
    /// be among them. They are its own when they leave it, not the next prompt's.
    #[test]
    fn the_last_rows_of_a_long_piece_land_with_it() {
        let z = |b: &str| alloc::format!("\x1b]1936;v1;{b}\x1b\\");
        for shape in ["pre", "table", "lines"] {
            let mut at_the_cap = 0;
            for n in 40..100usize {
                let (mut t, mut v) = (daylight_tile(40, 8), vt::Vt::new(40, 8));
                t.scrollback.set_max_cost(64 << 10);
                v.set_capture_events(true);
                let mut p = kaua_term::Producer::new(&v);
                let row = |i: usize| match shape {
                    "lines" if i + 3 < n => String::from("\r\n"),
                    "table" => z("row") + &z("cell") + &alloc::format!("p{i}") + &z("/cell") + &z("/row") + "\r\n",
                    _ => alloc::format!("p{i}\r\n"),
                };
                let (open, close) = match shape {
                    "pre" => (z("pre"), z("/pre")),
                    "table" => (z("table;cols=l"), z("/table")),
                    _ => (String::new(), String::new()),
                };
                let body = open + &(0..n).map(row).collect::<String>() + &close;
                seam_step(&mut t, &mut p, &mut v, seam_command("cmd", &body).as_bytes());
                let own = t.scrollback.frozen_blocks().iter().rposition(|b| b.kind == crate::transcript::BlockKind::Output).expect("premise: its block");
                let (id, before) = (t.scrollback.frozen_blocks()[own].id, t.scrollback.frozen_blocks()[own].cost);
                seam_step(&mut t, &mut p, &mut v, seam_command("next", &"z\r\n".repeat(20)).as_bytes());
                let b = t.scrollback.block_by_id(id).expect("premise: still there");
                at_the_cap += (before < (64 << 10) / 8 && b.cost >= (64 << 10) / 8) as usize;
                let rows: Vec<String> = match b.items.last() {
                    Some(Item::Pre(ls)) => ls.iter().map(|l| l.cells.iter().map(|c| c.ch).collect()).collect(),
                    Some(Item::Table(tb)) => tb.rows.iter().map(|r| r.iter().flatten().map(|c| c.ch).collect()).collect(),
                    Some(Item::Line(l)) if shape == "lines" => vec![l.cells.iter().map(|c| c.ch).collect()],
                    _ => panic!("{shape} of {n}: another item"),
                };
                assert_eq!(rows.last().map(|r| r.trim()), Some(alloc::format!("p{}", n - 1).as_str()), "{shape} of {n}");
            }
            assert!(at_the_cap > 0, "premise: some reach the cap on their last rows");
        }
    }

    /// What was on the screen when a command ended is its own, on the largest
    /// screen too and also where its block is full by then. Past that a full
    /// block takes nothing more, however many empty lines a program says.
    #[test]
    fn a_full_block_takes_a_screen_of_rows_and_no_more() {
        let (cols, rows) = (40usize, 400usize);
        let mut t = daylight_tile(cols, rows);
        let mut v = vt::Vt::with_palette(cols, rows, libhalcyon::theme::daylight_palette());
        t.scrollback.set_max_cost(256 << 10);
        v.set_capture_events(true);
        let mut p = kaua_term::Producer::new(&v);
        let said: String = (0..380).map(|i| alloc::format!("p{i} {}\r\n", "word ".repeat(6))).collect();
        let z = |b: &str| alloc::format!("\x1b]1936;v1;{b}\x1b\\");
        seam_step(&mut t, &mut p, &mut v, (z("zone;k=prompt") + "$ " + &seam_command("cmd", &said)).as_bytes());
        assert_eq!(t.scrollback.rows_left(), 0, "premise: all of it is on the screen at its end");
        let own = t.scrollback.frozen_blocks().iter().rfind(|b| b.kind == crate::transcript::BlockKind::Output).expect("premise: its block").id;
        seam_step(&mut t, &mut p, &mut v, seam_command("next", &"\r\n".repeat(900)).as_bytes());
        let b = t.scrollback.block_by_id(own).expect("premise: still there");
        assert!(b.cost > (256 << 10) / 8, "premise: past its cap");
        assert_eq!(b.items.len(), 380, "its own rows and no other's");
        seam_step(&mut t, &mut p, &mut v, (String::from("yes ''\r\n") + &z("/zone") + &z("zone;k=output")).as_bytes());
        let mut most = 0;
        for _ in 0..40 {
            seam_step(&mut t, &mut p, &mut v, "\r\n".repeat(100).as_bytes());
            most = t.scrollback.frozen_blocks().iter().map(|b| b.items.len()).fold(most, usize::max);
        }
        assert!((512..=1024 + rows).contains(&most), "a block of {most} lines");
    }

    /// The line behind a rule may leave the screen before a repaint shows it:
    /// the rule is placed then, and the next frame's line has none.
    #[test]
    fn a_rule_whose_line_has_left_the_screen_is_placed_once() {
        let z = |b: &str| alloc::format!("\x1b]1936;v1;{b}\x1b\\");
        for rows in [2usize, 3, 12] {
            let (mut t, mut v) = (daylight_tile(40, rows), vt::Vt::new(40, rows));
            v.set_capture_events(true);
            let mut p = kaua_term::Producer::new(&v);
            seam_step(&mut t, &mut p, &mut v, (z("rule") + &z("pre") + "code\r\n\r\n\r\n" + &z("/pre") + "text\r\n").as_bytes());
            let live = t.live_block().0;
            let rules = t.scrollback.frozen_blocks().iter().chain([t.scrollback.open_block(), &live])
                .flat_map(|b| b.items.iter()).filter(|i| matches!(i, Item::Rule)).count();
            assert_eq!(rules, 1, "{rows} rows");
        }
    }

    /// Audit F3, through the tile: `rule`, a text line, a newline, then an
    /// `em` open starting the next line -- the text line's cells ended the
    /// rule episode, so the open carries no rule and one rule frame places
    /// ONE rule on the live grid.
    #[test]
    fn one_rule_frame_places_one_rule_on_the_live_grid() {
        let mut t = Tile::new(20, 4, libhalcyon::theme::daylight_palette());
        frame(&mut t, 1, b"rule");
        assert_eq!(t.scrollback.rule_open(), Some(1));
        write(&mut t, vec![(0, 0, cs('a', 1)), (0, 1, cs('b', 1))], (1, 0));
        assert_eq!(t.scrollback.rule_open(), None, "cells after the rule end its episode");
        frame(&mut t, 2, b"em;class=dim");
        write(&mut t, vec![(1, 0, cs('x', 2)), (1, 1, cs('y', 2))], (1, 2));
        frame(&mut t, 3, b"/em");
        let (lb, _) = t.scrollback.live_block(
            t.grid.cells(),
            20,
            t.grid.content_rows(),
            t.grid.wrapped(),
            &t.spans,
        false,
        );
        let rules = lb.items.iter().filter(|i| matches!(i, Item::Rule)).count();
        assert_eq!(rules, 1, "one rule frame, one rule; items {}", lb.items.len());
        assert!(matches!(lb.items[0], Item::Rule), "the rule precedes the text line");
    }
    /// HALCYON-INSTRUMENT 14.6: a retained tile paints its state under the
    /// Instrument profile -- no caret; an ended tile's `Process ended`
    /// line in `secondary`; a disconnected tile's notice strip (`header`
    /// ground at least 32 tall, the `error` `!`) -- and under the legacy
    /// profile a fate changes NOTHING (the frozen affordance is what it
    /// was, op for op).
    #[test]
    fn a_retained_tile_paints_its_state_under_instrument_and_nothing_new_under_legacy() {
        use crate::chrome::Fate;
        let mut gs = GlyphSource::new_vendored(512);
        let inst = crate::layout::sheet_for(
            &libhalcyon::instrument::Bundle::builtin(libhalcyon::instrument::Profile::Instrument),
            100,
            crate::layout::TEST_DISPLAY_W,
        );
        let legacy = crate::layout::daylight_sheet(100);
        let (_, ch, _) = gs.mono_cell();
        let mk = || {
            let mut t = daylight_tile(20, 8);
            t.apply(Record::CellDiff {
                changed: vec![(0, 0, cell('h')), (0, 1, cell('i'))],
                cursor: (0, 2, true),
                wrapped: vec![],
                top_continues: false,
            });
            t
        };
        let (w, h) = (20 * 8, (8 * ch) as usize);
        let render = |t: &mut Tile, sheet: &Sheet, gs: &mut GlyphSource| {
            let mut c = Cartoon::new();
            t.render(&mut c, w, h, gs, sheet, &mut 0);
            c
        };
        let caret = |c: &Cartoon, accent: u32| {
            c.ops.iter().any(|op| matches!(op, Op::Rect { w: 2, color, .. } if *color == accent))
        };
        // Legacy: op for op the same with a fate as without (the ops
        // projected to tuples -- `Op` carries no Debug or Eq).
        let key = |c: &Cartoon| -> (Vec<(u8, i64, i64, i64, i64, i64, i64)>, Vec<(u32, i32)>) {
            let ops = c
                .ops
                .iter()
                .map(|op| match *op {
                    Op::Clear { color } => (0, color as i64, 0, 0, 0, 0, 0),
                    Op::Rect { x, y, w, h, color } => (1, x as i64, y as i64, w as i64, h as i64, color as i64, 0),
                    Op::Glyphs { atlas_gen, baseline_x, baseline_y, color, start, count } => {
                        (2, atlas_gen as i64, baseline_x as i64, baseline_y as i64, color as i64, start as i64, count as i64)
                    }
                    Op::Image { blob_id, x, y, w, h } => (3, blob_id as i64, x as i64, y as i64, w as i64, h as i64, 0),
                    Op::Embed { surface_ref, x, y, w, h } => (4, surface_ref as i64, x as i64, y as i64, w as i64, h as i64, 0),
                    Op::RectAlpha { x, y, w, h, color, alpha } => (5, x as i64, y as i64, w as i64, h as i64, color as i64, alpha as i64),
                    // Seven fields into six slots: alpha and radius share
                    // the last, which is a projection for equality only.
                    Op::Glow { x, y, w, h, color, alpha, radius } => {
                        (6, x as i64, y as i64, w as i64, h as i64, color as i64, ((alpha as i64) << 32) | radius as i64)
                    }
                    Op::Blur { x, y, w, h, radius } => {
                        (7, x as i64, y as i64, w as i64, h as i64, 0, radius as i64)
                    }
                })
                .collect();
            let runs = c.runs.iter().map(|r| (r.glyph, r.advance)).collect();
            (ops, runs)
        };
        let live = render(&mut mk(), &legacy, &mut gs);
        for fate in [Fate::Ended(3), Fate::Disconnected, Fate::Crashed] {
            let mut t = mk();
            t.fate = fate;
            let c = render(&mut t, &legacy, &mut gs);
            assert_eq!(key(&c), key(&live), "legacy unchanged under {:?}", fate);
        }
        assert!(caret(&live, legacy.accent));
        // Instrument, live: the caret.
        let c = render(&mut mk(), &inst, &mut gs);
        assert!(caret(&c, inst.accent));
        assert!(!c.ops.iter().any(|op| matches!(op, Op::Glyphs { color, .. } if *color == inst.inst.secondary)));
        // Ended: no caret, the final line.
        let mut t = mk();
        t.fate = Fate::Ended(3);
        let c = render(&mut t, &inst, &mut gs);
        assert!(!caret(&c, inst.accent), "no caret on a retained tile");
        assert!(
            c.ops.iter().any(|op| matches!(op, Op::Glyphs { color, .. } if *color == inst.inst.secondary)),
            "the `Process ended` line in secondary"
        );
        // Disconnected: the strip over the top, no caret.
        let mut t = mk();
        t.fate = Fate::Disconnected;
        let c = render(&mut t, &inst, &mut gs);
        assert!(!caret(&c, inst.accent));
        assert!(
            c.ops.iter().any(|op| matches!(op, Op::Rect { x: 0, y: 0, h, color, .. } if *color == inst.inst.header && *h >= 32)),
            "the notice strip's ground"
        );
        assert!(c.ops.iter().any(|op| matches!(op, Op::Glyphs { color, .. } if *color == inst.inst.error)), "the `!`");
        assert!(c.ops.iter().any(|op| matches!(op, Op::Rect { h: 1, color, .. } if *color == inst.inst.separator)), "its rule");
        // Crashed: no caret, no strip, no line -- the metadata carries the word.
        let mut t = mk();
        t.fate = Fate::Crashed;
        let c = render(&mut t, &inst, &mut gs);
        assert!(!caret(&c, inst.accent));
        assert!(!c.ops.iter().any(|op| matches!(op, Op::Rect { x: 0, y: 0, color, .. } if *color == inst.inst.header)));
    }
    /// Section 10's caret blink, at the seam where a STEP becomes a REPAINT.
    ///
    /// The second block pins 14.6 to an expectation read off the DOCUMENT,
    /// and it has to. `paints_caret` is both what the dirty rule consults and
    /// what the painter calls, so asserting the two AGREE is asserting a
    /// function equals itself -- it cannot fail, whatever the predicate says.
    /// Only an independent `want` catches a predicate that drifted, and the
    /// drift that matters is the retained tile: get it wrong and every dead
    /// child's tile repaints about twice a second, forever, to show a caret
    /// it does not have.
    #[test]
    fn the_caret_blink_reaches_the_paint_and_its_predicate_matches_it() {
        use crate::chrome::Fate;
        let mut gs = GlyphSource::new_vendored(512);
        let inst = crate::layout::sheet_for(
            &libhalcyon::instrument::Bundle::builtin(libhalcyon::instrument::Profile::Instrument),
            100,
            crate::layout::TEST_DISPLAY_W,
        );
        let legacy = crate::layout::daylight_sheet(100);
        let (_, ch, _) = gs.mono_cell();
        let (w, h) = (20 * 8, (8 * ch) as usize);
        let mk = |cursor_on: bool| {
            let mut t = daylight_tile(20, 8);
            t.apply(Record::CellDiff {
                changed: vec![(0, 0, cell('h')), (0, 1, cell('i'))],
                cursor: (0, 2, cursor_on),
                wrapped: vec![],
                top_continues: false,
            });
            t
        };
        let beam = |t: &mut Tile, sheet: &Sheet, gs: &mut GlyphSource| {
            let mut c = Cartoon::new();
            t.render(&mut c, w, h, gs, sheet, &mut 0);
            c.ops
                .iter()
                .any(|op| matches!(op, Op::Rect { w: 2, color, .. } if *color == sheet.accent))
        };

        // Both directions of the step. The first assertion alone would pass
        // on a painter that ignored the field entirely.
        let mut t = mk(true);
        assert!(beam(&mut t, &legacy, &mut gs), "the resting value is UP -- 9.5's static caret is PAINTED");
        t.caret_on = false;
        assert!(!beam(&mut t, &legacy, &mut gs), "the off half of the step hides it");
        t.caret_on = true;
        assert!(beam(&mut t, &legacy, &mut gs), "and the next cycle brings it back");

        // 14.6 + DECTCEM, stated independently of the code that implements
        // them, then required of BOTH the predicate and the beam.
        for fate in [Fate::Live, Fate::Ended(3), Fate::Disconnected, Fate::Crashed] {
            for cursor_on in [true, false] {
                for (sheet, is_inst) in [(&legacy, false), (&inst, true)] {
                    let want = cursor_on && !(is_inst && fate != Fate::Live);
                    let mut t = mk(cursor_on);
                    t.fate = fate;
                    t.caret_on = true;
                    assert_eq!(
                        t.paints_caret(is_inst),
                        want,
                        "14.6 at {:?} cursor={} inst={}",
                        fate,
                        cursor_on,
                        is_inst
                    );
                    assert_eq!(
                        beam(&mut t, sheet, &mut gs),
                        want,
                        "the beam follows it at {:?} cursor={} inst={}",
                        fate,
                        cursor_on,
                        is_inst
                    );
                }
            }
        }

        // A step dirties only a tile that can show it, and stores the phase
        // either way.
        let mut live = mk(true);
        assert!(live.set_caret_on(false, true), "a live tile with a cursor repaints");
        assert!(!live.set_caret_on(false, true), "the same step twice is not a second repaint");
        let mut hidden = mk(false);
        assert!(!hidden.set_caret_on(false, true), "no cursor to mark, so no repaint");
        assert!(!hidden.caret_on, "but the phase was stored, so it reappears in step");
        // The same tile, the same step, opposite profiles, opposite answers:
        // 14.6 suppresses a retained tile's caret under Instrument ONLY.
        let mut retained = mk(true);
        retained.fate = Fate::Ended(0);
        assert!(!retained.set_caret_on(false, true), "a retained tile has no caret under Instrument");
        retained.caret_on = true;
        assert!(retained.set_caret_on(false, false), "the legacy frozen affordance keeps its caret");
    }

    /// The pre-I-5b legacy RENDER, pinned as a fingerprint over the cartoon
    /// (every op's geometry and colour, the glyph runs' advances -- never
    /// an atlas id, which packing order owns) for a history tile without a
    /// mark, and in alt-screen. Read off the last sources that still gave the
    /// print of 69f71541, when the marked frame left it for a test of its own;
    /// the I-5b paddings, inks and grounds must leave it.
    fn fp_cart(h: &mut u64, c: &Cartoon) {
        use crate::layout::tests::{fnv, fp_i32, fp_u32};
        fp_u32(h, c.ops.len() as u32);
        for op in c.ops.iter() {
            match *op {
                Op::Clear { color } => {
                    fnv(h, b"C");
                    fp_u32(h, color);
                }
                Op::Rect { x, y, w, h: rh, color } => {
                    fnv(h, b"R");
                    fp_i32(h, x);
                    fp_i32(h, y);
                    fp_u32(h, w);
                    fp_u32(h, rh);
                    fp_u32(h, color);
                }
                Op::Glyphs { baseline_x, baseline_y, color, start, count, .. } => {
                    fnv(h, b"G");
                    fp_i32(h, baseline_x);
                    fp_i32(h, baseline_y);
                    fp_u32(h, color);
                    for r in c.runs[start as usize..(start + count) as usize].iter() {
                        fp_i32(h, r.advance);
                    }
                }
                _ => fnv(h, b"?"),
            }
        }
    }

    fn cart_fingerprint(c: &Cartoon) -> u64 {
        let mut h: u64 = 0xcbf29ce484222325;
        fp_cart(&mut h, c);
        h
    }

    fn render_fingerprint(sheet: &Sheet) -> u64 {
        use crate::layout::tests::fp_i32;
        let mut gs = GlyphSource::new_vendored(512);
        let mut h: u64 = 0xcbf29ce484222325;
        let mut hash_cart = |c: &Cartoon, content: i32, su: i32| {
            fp_i32(&mut h, content);
            fp_i32(&mut h, su);
            fp_cart(&mut h, c);
        };
        let (cw, ch, _) = gs.mono_cell();
        let mut t = history_tile(24, 8, 64);
        push_history(&mut t, 12, 3, 'h');
        t.apply(Record::CellDiff {
            changed: vec![(0, 0, cell('l')), (0, 1, cell('i')), (0, 2, cell('v')), (0, 3, cell('e')), (2, 0, cell('x'))],
            cursor: (2, 1, true),
            wrapped: vec![],
            top_continues: false,
        });
        let (w, hh) = ((24 * cw) as usize, (8 * ch) as usize);
        // What a reader sees is `a_selection_shows_on_the_ground_of_every_row`'s.
        for su0 in [0, 37] {
            let mut cart = Cartoon::new();
            let mut su = su0;
            let content = t.render(&mut cart, w, hh, &mut gs, sheet, &mut su);
            hash_cart(&cart, content, su);
        }
        t.apply(Record::Mode(ScreenMode::AltScreen));
        repaint_unchanged(&mut t);
        let mut cart = Cartoon::new();
        let content = t.render(&mut cart, w, hh, &mut gs, sheet, &mut 0);
        hash_cart(&cart, content, 0);
        h
    }

    // The producer follows every mode flip with its repaint of the whole
    // grid; this one repaints nothing, so a test keeps the cells it set up.
    fn repaint_unchanged(t: &mut Tile) {
        let (r, c, v) = t.grid.cursor();
        t.apply(Record::CellDiff {
            changed: vec![],
            cursor: (r as u16, c as u16, v),
            wrapped: vec![],
            top_continues: false,
        });
    }

    /// The older look is pinned to the pixel: a change to the Instrument's
    /// layout must not touch it. The value is that of the tree before I-5b but
    /// for one change on purpose: since a tile is one flow, the margins between
    /// the blocks of its history are those that the live screen always had.
    #[test]
    fn the_legacy_render_is_pinned() {
        let fp = render_fingerprint(&crate::layout::daylight_sheet(100));
        assert_eq!(fp, LEGACY_RENDER_FP, "legacy render drifted: got {fp:#018x}");
    }

    const LEGACY_RENDER_FP: u64 = 0xbfc4d4fbd3c88b77;

    // ---- I-5b: the document in the tile (7.5 / 7.7 / 14.7) ----

    fn inst_sheet() -> Sheet {
        crate::layout::sheet_for(
            &libhalcyon::instrument::Bundle::builtin(libhalcyon::instrument::Profile::Instrument),
            100,
            crate::layout::TEST_DISPLAY_W,
        )
    }

    /// 7.5 / 7.7: the Instrument tile pads the flow (28 / 38 / 50 at the
    /// reference display) and, once the content overflows, reserves the 8
    /// px lane -- the blocks re-lay narrower -- and paints the `dim` thumb
    /// ending 4 above the view's bottom while following the tail, higher
    /// while in history. Nothing of it under legacy.
    #[test]
    fn the_instrument_tile_pads_the_document_and_indicates_its_position_on_overflow() {
        let mut gs = GlyphSource::new_vendored(512);
        let s = inst_sheet();
        let (cw, ch, _) = gs.mono_cell();
        let (w, h) = ((60 * cw) as usize, (30 * ch) as usize);
        let thumb = |c: &Cartoon| -> Option<(i32, i32, i32)> {
            c.ops.iter().find_map(|op| match op {
                Op::Rect { x, y, w: 3, h, color } if *color == s.inst.dim => Some((*x, *y, *h as i32)),
                _ => None,
            })
        };
        // A short history: the flow is padded, nothing overflows.
        let mut t = history_tile(60, 30, 64);
        push_history(&mut t, 2, 1, 'h');
        let mut cart = Cartoon::new();
        let content = t.render(&mut cart, w, h, &mut gs, &s, &mut 0);
        assert!(content < h as i32);
        assert!(!t.lane);
        assert_eq!(t.heights_width, w as i32, "the full width");
        assert_eq!(thumb(&cart), None, "no indicator while the content fits");
        // pad_top + 2 blocks (24 + gap 15 each) + the tail + pad_bottom.
        assert!(content >= 28 + 50, "the paddings are in the content height ({content})");
        let first_glyph_y = cart.ops.iter().find_map(|op| match op {
            Op::Glyphs { baseline_y, .. } => Some(*baseline_y),
            _ => None,
        }).expect("a glyph");
        // The history is un-annotated: raw output, the terminal view -- 14
        // in, the row's 3, the ascent 11 -- under the top padding.
        assert_eq!(first_glyph_y, 28 + 14 + 3 + 11, "the first row sits under the top padding");
        // A long history: overflow.
        push_history(&mut t, 60, 1, 'h');
        let mut cart = Cartoon::new();
        let mut su = 0;
        let content = t.render(&mut cart, w, h, &mut gs, &s, &mut su);
        assert!(content > h as i32);
        assert!(t.lane, "the lane is reserved");
        assert_eq!(t.heights_width, w as i32 - 8, "the blocks re-laid inside the lane");
        let (x, y, th) = thumb(&cart).expect("the thumb");
        assert_eq!(x, w as i32 - 6);
        assert_eq!(y + th, h as i32 - 4, "following the tail: the end edge at V - 4");
        assert!(th >= 24);
        // In history: the thumb rises with the view.
        let mut cart = Cartoon::new();
        let mut su = 100;
        t.render(&mut cart, w, h, &mut gs, &s, &mut su);
        let (_, y2, th2) = thumb(&cart).expect("the thumb");
        assert!(y2 + th2 < h as i32 - 4, "not at the end while in history");
        assert_eq!(th2, th);
        // Legacy: neither the paddings nor the lane.
        let l = crate::layout::daylight_sheet(100);
        let mut t = history_tile(60, 30, 64);
        push_history(&mut t, 62, 1, 'h');
        let mut cart = Cartoon::new();
        t.render(&mut cart, w, h, &mut gs, &l, &mut 0);
        assert!(!t.lane);
        assert_eq!(t.heights_width, w as i32);
        assert!(!cart.ops.iter().any(|op| matches!(op, Op::Rect { w: 3, color, .. } if *color == l.inst.dim)));
    }

    /// r2 B-F1: the lane decision is BOUNDED (three passes at most, the
    /// lane winning a disagreement) and stable across frames -- the loop
    /// once rested on "narrowing never shortens", which a layout rule broke,
    /// and spun forever on ordinary content. A test that fails by hanging
    /// is not runnable, so the bound is pinned through the pass counter
    /// over a sweep of widths, and the next frame's single pass pins the
    /// stability.
    #[test]
    fn the_lane_decision_takes_at_most_three_passes_and_holds_the_next_frame() {
        let mut gs = GlyphSource::new_vendored(512);
        let s = inst_sheet();
        let (cw, ch, _) = gs.mono_cell();
        let h = (30 * ch) as usize;
        for cols in [20usize, 27, 33, 41, 48, 60, 77] {
            let w = (cols * cw as usize) + 5;
            let mut t = history_tile(60, 30, 64);
            push_history(&mut t, 60, 1, 'h');
            let mut cart = Cartoon::new();
            let content = t.render(&mut cart, w, h, &mut gs, &s, &mut 0);
            assert!(content > h as i32, "w={w}: the premise, an overflow");
            assert!(t.lane_passes >= 1 && t.lane_passes <= 3, "w={w}: {} passes", t.lane_passes);
            assert!(t.lane, "w={w}: an overflow reserves the lane");
            let lane = t.lane;
            let mut cart = Cartoon::new();
            t.render(&mut cart, w, h, &mut gs, &s, &mut 0);
            assert_eq!(t.lane_passes, 1, "w={w}: the next frame decides in one pass");
            assert_eq!(t.lane, lane, "w={w}: and keeps the decision");
        }
    }

    /// 7.7's stability: the lane decision, once taken, holds across frames
    /// (one re-lay at the flip, then a cache hit), and clears when the
    /// content fits again (a taller view).
    #[test]
    fn the_lane_decision_is_stable_across_frames_and_clears_when_the_content_fits() {
        let mut gs = GlyphSource::new_vendored(512);
        let s = inst_sheet();
        let (cw, ch, _) = gs.mono_cell();
        let (w, h) = ((60 * cw) as usize, (30 * ch) as usize);
        let mut t = history_tile(60, 30, 64);
        push_history(&mut t, 40, 1, 'h');
        let mut cart = Cartoon::new();
        t.render(&mut cart, w, h, &mut gs, &s, &mut 0);
        assert!(t.lane);
        let laid_first = t.laid_last;
        t.render(&mut cart, w, h, &mut gs, &s, &mut 0);
        assert!(t.lane);
        assert!(t.laid_last < laid_first, "the second frame lays no frozen block again ({} < {})", t.laid_last, laid_first);
        // A view tall enough for everything: the lane clears and the
        // blocks re-lay at the full width.
        t.render(&mut cart, w, h * 40, &mut gs, &s, &mut 0);
        assert!(!t.lane);
        assert_eq!(t.heights_width, w as i32);
    }

    /// 14.7: the raw application grid fills its rect in `terminal_bg` under
    /// Instrument (the remainder included; no rect for a cell on that
    /// ground) and an SGR italic cell is the Italic face; legacy keeps the
    /// pane surface and the Regular.
    #[test]
    fn the_alt_screen_is_terminal_bg_with_the_italic_cell_under_instrument() {
        let mut gs = GlyphSource::new_vendored(512);
        let s = inst_sheet();
        let (cw, ch, _) = gs.mono_cell();
        let mut t = Tile::new(20, 4, s.theme.terminal);
        t.apply(Record::Mode(ScreenMode::AltScreen));
        let ital = Cell { ch: 'x', fg: s.theme.terminal.fg, bg: s.theme.terminal.bg, attrs: ATTR_ITALIC, span: 0 };
        let mut roman = ital;
        roman.attrs = 0;
        roman.ch = 'y';
        t.apply(Record::CellDiff {
            changed: vec![(0, 0, ital), (0, 1, roman)],
            cursor: (0, 2, true),
            wrapped: vec![],
            top_continues: false,
        });
        let id_i = gs.glyph(crate::raster::FACE_MONO_ITALIC, s.mono_grid_px, 'x').unwrap().glyph;
        let id_r = gs.glyph(FACE_MONO, s.mono_grid_px, 'y').unwrap().glyph;
        let id_x_roman = gs.glyph(FACE_MONO, s.mono_grid_px, 'x').unwrap().glyph;
        assert_ne!(id_i, id_x_roman, "the Italic cell is a distinct raster");
        let mut cart = Cartoon::new();
        let (w, h) = ((20 * cw) as usize, (4 * ch) as usize);
        t.render(&mut cart, w, h, &mut gs, &s, &mut 0);
        assert!(matches!(cart.ops.first(), Some(Op::Clear { color }) if *color == s.theme.terminal.bg), "terminal_bg");
        assert!(!cart.ops.iter().any(|op| matches!(op, Op::Rect { color, .. } if *color == s.theme.terminal.bg)), "no per-cell rect on the ground");
        let ids: Vec<u32> = cart.runs.iter().map(|r| r.glyph).collect();
        assert!(ids.contains(&id_i) && ids.contains(&id_r), "the italic cell paints the Italic face, the roman the Regular ({ids:?})");
        assert!(!ids.contains(&id_x_roman));
        // Legacy: the surface, and the Regular for both.
        let l = crate::layout::daylight_sheet(100);
        let mut cart = Cartoon::new();
        t.render(&mut cart, w, h, &mut gs, &l, &mut 0);
        assert!(matches!(cart.ops.first(), Some(Op::Clear { color }) if *color == l.ground));
        let ids: Vec<u32> = cart.runs.iter().map(|r| r.glyph).collect();
        assert!(ids.contains(&id_x_roman) && !ids.contains(&id_i));
    }

    // --- TC-1b: the history chord (HALCYON 14.13) ---------------------------

    fn osc(serial: u32, body: &str) -> Record {
        Record::Control(Control::Osc1936Raw {
            serial,
            frame: alloc::format!("\x1b]1936;v1;{}\x1b\\", body).into_bytes(),
        })
    }

    fn grid_text(t: &Tile, r: usize) -> alloc::string::String {
        t.grid.row(r).iter().map(|c| c.ch).collect()
    }

    #[test]
    fn forget_history_keeps_the_live_screen_its_links_and_its_look() {
        let cs = |ch: char, span: u32| Cell {
            ch,
            fg: 0xFFFFFF,
            bg: 0,
            attrs: 0,
            span,
        };
        let mut t = daylight_tile(8, 2);
        t.apply(scrolled(&t, vec![false], vec![vec![cs('p', 0), cs('q', 0)]]));
        t.apply(osc(1, "obj;type=path;ref=/bin"));
        t.apply(Record::CellDiff {
            changed: vec![(0, 0, cs('b', 1)), (0, 1, cs('i', 1)), (0, 2, cs('n', 1))],
            cursor: (0, 3, true),
            wrapped: vec![],
            top_continues: false,
        });
        t.apply(osc(2, "/obj"));
        // The zone cut freezes the path's block while the path is on screen.
        t.apply(osc(3, "zone;k=prompt"));
        assert_eq!(t.scrollback.frozen_blocks().len(), 1);
        let screen = grid_text(&t, 0);
        t.forget_history();
        assert!(
            t.scrollback.frozen_blocks().is_empty(),
            "the history is gone"
        );
        assert!(t.scrollback.open_block().items.is_empty());
        assert_eq!(grid_text(&t, 0), screen, "the live screen is untouched");
        assert_eq!(row_objs(&t.live_block().0, 0), ["bin -> path /bin"], "and its path still resolves");
        // Leaving the grid later, the row brings its object along.
        t.apply(scrolled(&t, vec![false], vec![vec![cs('b', 1), cs('i', 1), cs('n', 1)]]));
        assert_eq!(row_objs(t.scrollback.open_block(), 0), ["bin -> path /bin"]);
    }

    #[test]
    fn forget_history_releases_the_images_only_forgotten_lines_named() {
        use crate::transcript::SPAN_MAP_ENTRIES;
        let cs = |ch: char, span: u32| Cell {
            ch,
            fg: 0xFFFFFF,
            bg: 0,
            attrs: 0,
            span,
        };
        let caption = |n: u128| alloc::format!("obj;type=inline-image;ref={:032x}", n);
        let mut t = daylight_tile(40, 2);
        // Images A and C each captioned in a zone that holds a row, so each
        // freezes at the next cut (an empty block is dropped, not frozen);
        // image B's zone stays open.
        let mut serial = 0u32;
        for (n, ch) in [(0xa, 'a'), (0xc, 'c')] {
            t.apply(osc(serial + 1, "zone;k=output"));
            t.apply(osc(serial + 2, &caption(n)));
            t.apply(osc(serial + 3, "/obj"));
            t.apply(scrolled(&t, vec![false], vec![vec![cs(ch, serial + 2)]]));
            serial += 3;
        }
        t.apply(osc(7, "zone;k=output"));
        t.apply(osc(8, &caption(0xb)));
        t.apply(osc(9, "/obj"));
        assert_eq!(
            t.scrollback.frozen_blocks().len(),
            2,
            "premise: A's and C's zones are history"
        );
        // The ring turns over A's zone's slots: no live cell can name it now,
        // while C's zone is still named.
        for s in 1..=3u32 {
            t.apply(osc(s + SPAN_MAP_ENTRIES as u32, "em;class=dim"));
        }
        for n in [0xa, 0xb, 0xc] {
            assert!(t.place_image(n, 1, 1, vec![1]));
        }
        t.forget_history();
        assert!(!t.media.contains(0xa), "A: only forgotten history named it");
        assert!(
            t.media.contains(0xc),
            "C: the span ring still names its caption, so its husk keeps it"
        );
        assert!(
            t.media.contains(0xb),
            "B: the ring names its caption, in the open zone"
        );
    }

    #[test]
    fn a_clear_then_the_history_chord_leaves_an_empty_unpinned_tile() {
        let cs = |ch: char| Cell {
            ch,
            fg: 0xFFFFFF,
            bg: 0,
            attrs: 0,
            span: 0,
        };
        let mut t = daylight_tile(8, 3);
        t.apply(scrolled(&t, vec![false], vec![vec![cs('h'), cs('i')]]));
        t.apply(Record::Control(Control::ScreenErased));
        assert!(t.pinned, "the clear pinned the view against its history");
        t.forget_history();
        assert!(!t.pinned, "the pin goes with the history it pinned against");
        assert!(t.scrollback.frozen_blocks().is_empty());
        assert!(t.scrollback.open_block().items.is_empty());
    }

    // A grid of `lines` (row-major, each padded to `cols`) as one CellDiff
    // covering every cell -- the producer's repaint -- with its wrap flags
    // and its top flag (`top`: the row above row 0 continues into it). In
    // the daylight tile's default ink, as a producer's blanks are: a blank
    // in any other ink is content to the reflow, and re-cuts as a character.
    fn whole_grid(cols: usize, lines: &[(&str, bool)], cursor: (u16, u16), top: bool) -> Record {
        let pal = libhalcyon::theme::daylight_palette();
        let cell = |ch: char| Cell {
            ch,
            fg: pal.fg,
            bg: pal.bg,
            attrs: 0,
            span: 0,
        };
        let mut changed = Vec::new();
        for (r, (text, _)) in lines.iter().enumerate() {
            let chars: Vec<char> = text.chars().collect();
            for c in 0..cols {
                changed.push((r as u16, c as u16, cell(chars.get(c).copied().unwrap_or(' '))));
            }
        }
        Record::CellDiff {
            changed,
            cursor: (cursor.0, cursor.1, true),
            wrapped: lines.iter().map(|&(_, w)| w).collect(),
            top_continues: top,
        }
    }

    // The records a producer emitted, through the wire both ways, into the
    // tile (seam_step's second half).
    fn seam_send(t: &mut Tile, out: Vec<Record>) {
        for rec in out {
            let mut buf = Vec::new();
            kaua_term::wire::encode_record(&rec, &mut buf);
            let back = kaua_term::wire::parse_record(buf[0], &buf[5..])
                .expect("the producer's own record must parse");
            assert_eq!(back, rec, "the wire round-trip is lossless");
            t.apply(back);
        }
    }

    // The producer's side of a resize, as kaua-term's apply_resize does it:
    // the vt re-cut, the rows it pushed off the top, the ack, the repaint.
    fn seam_resized(p: &mut kaua_term::Producer, v: &mut vt::Vt, cols: usize, rows: usize) -> Vec<Record> {
        let mut out = Vec::new();
        p.resize(v, cols, rows, &mut |b| out.extend(kaua_term::records(b)));
        out
    }

    #[test]
    fn esc_is_the_apps_until_the_normal_screen_is_repainted() {
        // A full-screen app exits: the mode flip is a record of its own, and
        // the main screen's repaint can be reads behind it. Until it lands
        // the grid shows the app's last frame, and Esc is still the app's.
        let (mut t, mut p, mut v) = seam_tile(8, 4, b"a\r\n$");
        assert!(t.normal_screen_shown(), "premise: the normal screen shows");
        assert!(t.modal_key(0, 0x1b, 0, 1), "premise: Esc enters Normal mode");
        seam_step(&mut t, &mut p, &mut v, b"\x1b[?1049h");
        assert!(!t.normal_screen_shown(), "premise: the app's screen is up");
        assert!(!t.modal_key(0, 0x1b, 0, 1), "the app's screen: Esc is the app's");
        let mut out = Vec::new();
        p.feed(&mut v, b"\x1b[?1049l", &mut out);
        let at = out
            .iter()
            .position(|r| matches!(r, Record::Mode(ScreenMode::Normal)))
            .expect("premise: the producer flips the mode");
        let repaint = out.split_off(at + 1);
        seam_send(&mut t, out);
        assert_eq!(t.mode, ScreenMode::Normal, "premise: the tile's mode is normal");
        assert!(!t.normal_screen_shown(), "the grid still shows the app's frame");
        assert!(!t.modal_key(0, 0x1b, 0, 1), "Esc is still the app's");
        seam_send(&mut t, repaint);
        assert!(t.normal_screen_shown(), "the repaint landed: the normal screen shows");
        assert!(t.modal_key(0, 0x1b, 0, 1), "Esc enters Normal mode again");
    }

    #[test]
    fn the_modal_gate_takes_a_press_in_normal_mode_and_the_esc_that_enters_it() {
        // An inspected tile keeps every key, pressed or repeated; before that
        // only Esc's press goes to the transcript, and a release never does.
        let mut t = daylight_tile(8, 4);
        assert!(t.normal_screen_shown(), "premise: the normal screen shows");
        let k = u32::from('k');
        assert!(t.modal_key(0, 0x1b, 0, 1), "Esc begins it");
        assert!(!t.modal_key(0, 0x1b, 0, 0), "a release is nobody's");
        assert!(!t.modal_key(0, 0x1b, 0, 2), "an Esc repeat with no press here is the program's");
        assert!(t.begins(0, 0x1b, 0, 1) && !t.begins(0, 0x1b, 0, 2), "and need not wait for a frame");
        assert!(!t.modal_key(0, k, 0, 1), "a key is the program's");
        t.inspect();
        assert!(t.modal_key(0, k, 0, 1), "the transcript keeps a key");
        assert!(t.modal_key(0, k, 0, 2), "and its repeat");
        assert!(t.modal_key(0, 0x1b, 0, 1), "and Esc");
        assert!(!t.modal_key(0, k, 0, 0), "a release never reaches it");
        t.apply(Record::Mode(ScreenMode::AltScreen));
        assert!(t.modal_key(0, k, 0, 1), "whatever the program does to its screen");
        t.leave_inspection();
        assert!(!t.modal_key(0, 0x1b, 0, 1), "which is then the app's, with its Esc");
    }

    // A seam tile of eight columns and six rows showing the shell's `bytes`,
    // its prompt on the last row; a full-screen app ran with its cursor on
    // its own last row, then exited. The mode flip is applied; the main
    // screen's repaint, the next read, is returned.
    fn app_exit_before_its_repaint(bytes: &[u8]) -> (Tile, kaua_term::Producer, vt::Vt, Vec<Record>) {
        let (mut t, mut p, mut v) = seam_tile(8, 6, bytes);
        seam_step(&mut t, &mut p, &mut v, b"\x1b[?1049h\x1b[6;1Hstatus");
        assert_eq!(t.grid.cursor().0, 5, "premise: the app's cursor is on its last row");
        let mut out = Vec::new();
        p.feed(&mut v, b"\x1b[?1049l", &mut out);
        let at = out
            .iter()
            .position(|r| matches!(r, Record::Mode(ScreenMode::Normal)))
            .expect("premise: the producer flips the mode");
        let repaint = out.split_off(at + 1);
        seam_send(&mut t, out);
        (t, p, v, repaint)
    }

    #[test]
    fn a_resize_before_the_normal_screens_repaint_counts_no_row_of_the_apps_frame() {
        // The app's last frame is still on the grid when a drag shrinks the
        // tile. Reflowed, it would count the three rows the app's cursor
        // slides past as rows that left; the producer's reply carries three
        // real ones. Cropped, as the alt screen is, nothing is counted until
        // the reply's rows arrive.
        let (mut shown, _, _, repaint) = app_exit_before_its_repaint(b"m0\r\nm1\r\nm2\r\nm3\r\nm4\r\n$");
        seam_send(&mut shown, repaint);
        let left = shown.scrollback.rows_left();
        shown.resize(8, 3);
        assert_eq!(shown.scrollback.rows_left(), left + 3, "control: the normal screen's reflow drops three rows");
        let (mut t, mut p, mut v, repaint) = app_exit_before_its_repaint(b"m0\r\nm1\r\nm2\r\nm3\r\nm4\r\n$");
        assert!(!t.normal_screen_shown(), "premise: the app's frame is on the grid");
        let counts = (t.scrollback.rows_left(), t.scrollback.rows_scrolled());
        t.resize(8, 3);
        assert_eq!(
            (t.scrollback.rows_left(), t.scrollback.rows_scrolled()),
            counts,
            "no row of the app's frame left the grid"
        );
        seam_send(&mut t, repaint);
        assert_eq!(grid_text(&t, 0).trim_end(), "m0", "premise: the repaint's top rows show");
        seam_send(&mut t, seam_resized(&mut p, &mut v, 8, 3));
        assert_eq!(grid_text(&t, 0).trim_end(), "m3", "premise: the producer's window slid past m0, m1 and m2");
        t.inspect();
        assert_eq!(whole(&t), "m0\nm1\nm2\nm3\nm4\n$");
    }

    #[test]
    fn the_apps_last_frame_paints_as_its_grid_until_the_normal_screens_repaint() {
        // Until the main screen's repaint lands the grid holds the app's last
        // frame: it paints as the app painted it, the mono grid alone, not
        // as normal-screen rows laid out beneath the history.
        let mut gs = GlyphSource::new_vendored(512);
        let sheet = crate::layout::daylight_sheet(100);
        let (cw, ch, _) = gs.mono_cell();
        let (w, h) = ((8 * cw) as usize, (6 * ch) as usize);
        let mut cart = Cartoon::new();
        let (mut t, _, _, repaint) =
            app_exit_before_its_repaint(b"h0\r\nh1\r\nm0\r\nm1\r\nm2\r\nm3\r\nm4\r\n$");
        let pending = t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0);
        assert_eq!(pending, 6 * ch, "the app's frame paints as the mono grid alone");
        seam_send(&mut t, repaint);
        let shown = t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0);
        assert!(shown > pending, "control: the normal screen lays its rows beneath the history ({shown} > {pending})");
    }

    #[test]
    fn the_apps_last_frame_keeps_the_terminal_ground_until_the_repaint() {
        // HALCYON-INSTRUMENT 14.7: the raw application grid sits on
        // terminal_bg -- the app's last frame too, while the normal screen's
        // repaint is on its way.
        let mut gs = GlyphSource::new_vendored(512);
        let s = inst_sheet();
        assert_ne!(s.ground, s.theme.terminal.bg, "premise: the two grounds differ");
        let (cw, ch, _) = gs.mono_cell();
        let (w, h) = ((8 * cw) as usize, (4 * ch) as usize);
        let mut t = Tile::new(8, 4, s.theme.terminal);
        let diff = |c: char| Record::CellDiff {
            changed: vec![(3, 0, cell(c))],
            cursor: (3, 1, true),
            wrapped: vec![],
            top_continues: false,
        };
        t.apply(Record::Mode(ScreenMode::AltScreen));
        t.apply(diff('x'));
        t.apply(Record::Mode(ScreenMode::Normal));
        let mut cart = Cartoon::new();
        t.render(&mut cart, w, h, &mut gs, &s, &mut 0);
        assert!(
            matches!(cart.ops.first(), Some(Op::Clear { color }) if *color == s.theme.terminal.bg),
            "the app's frame keeps terminal_bg"
        );
        t.apply(diff('$'));
        t.render(&mut cart, w, h, &mut gs, &s, &mut 0);
        assert!(
            matches!(cart.ops.first(), Some(Op::Clear { color }) if *color == s.ground),
            "control: the normal screen sits on the sheet's ground"
        );
    }

    // A seam tile of eight columns and six rows showing the shell's `bytes`;
    // the shell prints `typed` and a full-screen app starts in the same read.
    // The mode flip is applied; the app's first paint, the next read, is
    // returned.
    fn app_start_before_its_paint(cols: usize, bytes: &[u8], typed: &[u8]) -> (Tile, Vec<Record>) {
        let (mut t, mut p, mut v) = seam_tile(cols, 6, bytes);
        let mut feed = Vec::from(typed);
        feed.extend_from_slice(b"\x1b[?1049h");
        let mut out = Vec::new();
        p.feed(&mut v, &feed, &mut out);
        let at = out
            .iter()
            .position(|r| matches!(r, Record::Mode(ScreenMode::AltScreen)))
            .expect("premise: the producer flips the mode");
        let paint = out.split_off(at + 1);
        seam_send(&mut t, out);
        (t, paint)
    }

    #[test]
    fn the_shells_frame_paints_as_before_until_the_apps_first_paint() {
        // A full-screen app starts: its first paint (the blank alt screen, a
        // whole grid) can be reads behind the mode flip. Until it lands the
        // grid holds the shell's screen, which paints as it did -- beneath the
        // history, its soft-wrapped line joined -- not as a raw cell grid.
        let mut gs = GlyphSource::new_vendored(512);
        let sheet = crate::layout::daylight_sheet(100);
        let (cw, ch, _) = gs.mono_cell();
        let (w, h) = ((16 * cw) as usize, (6 * ch) as usize);
        let mut cart = Cartoon::new();
        // What the tile paints, every op, not only its height.
        let mut paint_of = |t: &mut Tile| {
            let content = t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0);
            (content, cart_fingerprint(&cart))
        };
        // Narrow letters, and wide enough that joining the rows changes the paint (asserted below).
        let bytes = b"h0\r\nh1\r\nh2\r\niiiiiiiiiiiiiiiiiiii\r\nm1\r\n$ ";
        let typed = b"h0\r\nh1\r\nh2\r\niiiiiiiiiiiiiiiiiiii\r\nm1\r\n$ vi";
        let (mut before, ..) = seam_tile(16, 6, typed);
        assert!(before.grid.wrapped().iter().any(|&w| w), "premise: the shell's screen holds a soft-wrapped row");
        let shown = paint_of(&mut before);
        // The same frame repainted without its wrap flags, as the alt screen's would say.
        let (mut split, ..) = seam_tile(16, 6, typed);
        repaint_unchanged(&mut split);
        assert_ne!(paint_of(&mut split), shown, "premise: the paint tells the joined line from its rows split");
        let (mut t, paint) = app_start_before_its_paint(16, bytes, b"vi");
        assert_eq!(t.grid.wrapped(), before.grid.wrapped(), "the shell's frame keeps its wrap flags");
        assert_eq!(paint_of(&mut t), shown, "the shell's frame paints as it did before the flip");
        seam_send(&mut t, paint);
        assert_eq!(paint_of(&mut t).0, 6 * ch, "control: the app's paint is the mono grid alone");
    }

    #[test]
    fn the_shells_frame_keeps_the_sheets_ground_until_the_apps_first_paint() {
        // HALCYON-INSTRUMENT 14.7: the rich document sits on the sheet's
        // ground -- the shell's last frame too, while the app's first paint
        // (the raw grid, on terminal_bg) is on its way.
        let mut gs = GlyphSource::new_vendored(512);
        let s = inst_sheet();
        assert_ne!(s.ground, s.theme.terminal.bg, "premise: the two grounds differ");
        let (cw, ch, _) = gs.mono_cell();
        let (w, h) = ((8 * cw) as usize, (4 * ch) as usize);
        let mut t = Tile::new(8, 4, s.theme.terminal);
        let diff = |c: char| Record::CellDiff {
            changed: vec![(3, 0, cell(c))],
            cursor: (3, 1, true),
            wrapped: vec![],
            top_continues: false,
        };
        t.apply(diff('$'));
        t.apply(Record::Mode(ScreenMode::AltScreen));
        let mut cart = Cartoon::new();
        t.render(&mut cart, w, h, &mut gs, &s, &mut 0);
        assert!(
            matches!(cart.ops.first(), Some(Op::Clear { color }) if *color == s.ground),
            "the shell's frame keeps the sheet's ground"
        );
        t.apply(diff(' '));
        t.render(&mut cart, w, h, &mut gs, &s, &mut 0);
        assert!(
            matches!(cart.ops.first(), Some(Op::Clear { color }) if *color == s.theme.terminal.bg),
            "control: the app's paint sits on terminal_bg"
        );
    }

    #[test]
    fn rows_of_a_reply_the_grid_moved_past_open_the_re_cut_again() {
        // Narrowed, widened, narrowed and widened again before any reply; the
        // producer applies each. Its reply to the first widen settles at the
        // grid's dims, early. Its next narrow sheds rows four columns wide,
        // and a paint can fall between those rows and the repaint behind them
        // (a whole-grid diff spans many reads). Four columns wide they are no
        // rows of this grid, so none of its rows is hidden for them: they open
        // the re-cut again, and the last reply settles it.
        let (mut t, mut p, mut v) = seam_tile(8, 4, b"aaaaaaaa\r\nbbbbbbbb\r\ncccccccc\r\n$");
        for (cols, rows) in [(4, 4), (8, 4), (4, 4), (8, 4)] {
            t.resize(cols, rows);
        }
        let first_narrow = seam_resized(&mut p, &mut v, 4, 4);
        let first_widen = seam_resized(&mut p, &mut v, 8, 4);
        let mut output = Vec::new();
        p.feed(&mut v, b"\r\nyyyyyyyy\r\n$", &mut output);
        let mut narrow = seam_resized(&mut p, &mut v, 4, 4);
        let widen = seam_resized(&mut p, &mut v, 8, 4);
        seam_send(&mut t, first_narrow);
        seam_send(&mut t, first_widen);
        assert_eq!(t.scrollback.rewraps() % 2, 0, "premise: the reply to the first widen settled, early");
        seam_send(&mut t, output);
        // The narrow's rows arrive; its ack and repaint are still unread.
        let ack = narrow
            .iter()
            .position(|r| matches!(r, Record::Control(Control::WinsizeAck)))
            .expect("premise: the producer acks the narrow");
        let reply = narrow.split_off(ack);
        assert!(!narrow.is_empty(), "premise: the narrow shed rows ahead of its ack");
        seam_send(&mut t, narrow);
        assert_eq!(t.scrollback.rewraps() % 2, 1, "rows of four columns open the re-cut");
        assert_eq!(t.scrollback.rows_here(), 0, "and hide nothing of a grid of eight");
        seam_send(&mut t, reply);
        assert_eq!(t.scrollback.rewraps() % 2, 1, "the repaint at four columns leaves it open");
        seam_send(&mut t, widen);
        assert_eq!(t.scrollback.rewraps() % 2, 0, "the last reply settled the re-cut");
        assert_eq!(t.grid.cursor().0, 2, "premise: the last reply's prompt is row 2");
    }

    #[test]
    fn only_the_acked_repaint_at_the_grids_dims_settles() {
        // A whole-grid diff with no ack before it (an alt-screen switch, a
        // palette re-emit) is no resize's reply, and an acked repaint at
        // other dims answers an earlier resize: neither settles.
        let mut t = daylight_tile(8, 4);
        t.apply(whole_grid(8, &[("a", false), ("b", false), ("c", false), ("d", false)], (3, 1), false));
        t.resize(8, 2);
        assert_eq!(t.scrollback.rows_scrolled(), 2, "premise: the mirror slid past a and b");
        t.apply(whole_grid(8, &[("c", false), ("d", false)], (1, 1), false));
        assert_eq!(t.scrollback.rows_scrolled(), 2, "no ack: no settle");
        t.apply(Record::Control(Control::WinsizeAck));
        t.apply(whole_grid(8, &[("a", false), ("b", false), ("c", false), ("d", false)], (3, 1), false));
        assert_eq!(t.scrollback.rows_scrolled(), 2, "an acked repaint at other dims settles nothing");
        assert_eq!(t.scrollback.rewraps() % 2, 0, "nor, at the grid's width, opens a re-cut");
        t.apply(whole_grid(8, &[("c", false), ("d", false)], (1, 1), false));
        assert_eq!(t.scrollback.rows_scrolled(), 2, "and its ack is spent");
        t.apply(Record::Control(Control::WinsizeAck));
        t.apply(whole_grid(8, &[("c", false), ("d", false)], (1, 1), false));
        assert_eq!(t.scrollback.rows_scrolled(), 0, "the acked repaint at the grid's dims settles");
        // A new width re-cuts the grid until its repaint.
        t.resize(4, 2);
        assert_eq!(t.scrollback.rewraps() % 2, 1, "a new width opens a re-cut");
        t.apply(Record::Control(Control::WinsizeAck));
        t.apply(whole_grid(4, &[("c", false), ("d", false)], (1, 1), false));
        assert_eq!(t.scrollback.rewraps() % 2, 0, "its repaint settles it");
        // The ack names no resize: a reply at another width answers one the
        // grid moved past, and the producer's lines are cut at that width.
        t.apply(Record::Control(Control::WinsizeAck));
        t.apply(whole_grid(8, &[("c", false), ("d", false)], (1, 1), false));
        assert_eq!(t.scrollback.rewraps() % 2, 1, "a reply at another width reopens the re-cut");
        t.apply(Record::Control(Control::WinsizeAck));
        t.apply(whole_grid(4, &[("c", false), ("d", false)], (1, 1), false));
        assert_eq!(t.scrollback.rewraps() % 2, 0, "and the reply at the grid's dims closes it");
        // On the alt screen too: the producer re-cuts its main screen
        // beneath it.
        t.apply(Record::Mode(ScreenMode::AltScreen));
        t.resize(6, 2);
        assert_eq!(t.scrollback.rewraps() % 2, 1, "a new width on the alt screen opens a re-cut");
        t.apply(Record::Control(Control::WinsizeAck));
        t.apply(whole_grid(6, &[("c", false), ("d", false)], (1, 1), false));
        assert_eq!(t.scrollback.rewraps() % 2, 0, "its repaint settles it");
        t.apply(Record::Control(Control::WinsizeAck));
        t.apply(whole_grid(4, &[("c", false), ("d", false)], (1, 1), false));
        assert_eq!(t.scrollback.rewraps() % 2, 1, "and a reply at another width reopens it");
    }

    #[test]
    fn forget_history_keeps_an_image_not_yet_captioned() {
        // `view` uploads first and captions after: an image no object names
        // yet is not history.
        let mut t = daylight_tile(40, 2);
        t.apply(osc(1, "zone;k=output"));
        assert!(t.place_image(0xd, 1, 1, vec![1]));
        t.forget_history();
        assert!(t.media.contains(0xd));
    }

    /// A frame lays and keeps what its view shows. The oracle is the same tile
    /// drawn so tall that all of it is in view: a frame at any place in the
    /// history is those rows of it.
    #[test]
    fn a_frame_is_the_whole_tile_cut_to_its_view() {
        let mut gs = GlyphSource::new_vendored(512);
        let sheet = crate::layout::daylight_sheet(100);
        let mut t = daylight_tile(40, 6);
        let line = |text: &str, span: u32| -> Vec<Cell> { text.chars().map(|c| Cell { span, ..cell(c) }).collect() };
        let scroll = |t: &mut Tile, rows: Vec<Vec<Cell>>| {
            t.apply(scrolled(&t, vec![false; rows.len()], rows));
        };
        assert!(t.place_image(0xa, 64, 900, (0..64 * 900).map(|p| 0xFF00_0000 | p).collect()));
        assert!(t.place_image(0xb, 50, 40, (0..2000).map(|p| 0xFF10_0000 | p).collect()));
        t.apply(osc(1, "zone;k=output"));
        t.apply(osc(2, &alloc::format!("obj;type=inline-image;ref={:032x}", 0xau128)));
        t.apply(osc(3, "/obj"));
        t.apply(osc(4, &alloc::format!("obj;type=inline-image;ref={:032x}", 0xbu128)));
        t.apply(osc(5, "/obj"));
        for part in 0..3 {
            for i in 0..90 {
                let zone = if part == 0 { 5 } else { 7 };
                scroll(&mut t, vec![line(&alloc::format!("part {part} line {i} of a long history"), zone)]);
            }
            scroll(&mut t, vec![line("a tall picture", 2), line("a small one", 4)]);
            if part == 0 {
                t.apply(osc(6, "/zone"));
                t.apply(osc(7, "zone;k=output"));
            }
        }
        let row = |r: u16, cells: Vec<Cell>| cells.into_iter().enumerate().map(move |(c, cell)| (r, c as u16, cell));
        t.apply(Record::CellDiff {
            changed: row(0, line("a tall picture", 2)).chain(row(1, line("the prompt", 0))).collect(),
            cursor: (1, 4, true),
            wrapped: vec![],
            top_continues: false,
        });
        assert!(t.scrollback.frozen_blocks().iter().any(|b| b.items.len() > 80), "premise: a long frozen block");
        assert!(t.scrollback.open_block().items.len() > 150, "premise: a long open one");

        let (w, h) = (300usize, 260usize);
        t.inspect();
        let i = t.insp().unwrap();
        let (hist, last) = (i.history_rows(), i.row_count() - 1);
        let mut most = 0;
        // Nobody reads; and one does, from a row, with what is selected down to it or without.
        for (row, from) in [
            (None, None),
            (Some(0), None),
            (Some(50), Some(40)),
            (Some(hist - 100), Some(40)),
            (Some(hist - 3), None),
            (Some(hist), Some(40)),
            (Some(last), None),
        ] {
            t.leave_inspection();
            if let Some(row) = row {
                t.inspect();
                go_row(&mut t, row);
                if let Some(from) = from {
                    let Reader { i, still, .. } = &mut **t.reader.as_mut().unwrap();
                    i.select(&still.scrollback, (from, 0), (row, 3), Unit::Char);
                }
            }
            let mut draw = |t: &mut Tile, h: usize, su: &mut i32| {
                let mut cart = Cartoon::new();
                t.view_moved();
                let content = t.render(&mut cart, w, h, &mut gs, &sheet, su);
                let mut px = vec![0u32; w * h];
                cartoon::execute(&cart, &gs.packer.store, &cart.blobs, &mut px, w, None);
                let (mut held, mut flowed) = (Cartoon::new(), vec![1u32; w * h]);
                t.render_onto(&mut Canvas::onto(&mut held, &mut flowed, w), w, h, &mut gs, &sheet, su);
                assert!(flowed == px, "a frame painted as it comes is the frame of its list");
                assert!(held.ops.is_empty() && held.blobs.blobs.is_empty(), "and leaves nothing behind");
                let copied: usize = cart.blobs.blobs.iter().map(|b| b.argb.capacity()).sum();
                (content, px, copied, cart.ops.len())
            };
            let (content, _, _, _) = draw(&mut t, 1, &mut 0);
            let (again, mut whole, _, ops) = draw(&mut t, content as usize, &mut 0);
            assert_eq!(again, content);
            let of_the_middle = whole.iter().filter(|&&p| p == 0xFF00_0000 | (64 * 450 + 32)).count();
            assert_eq!(of_the_middle, 4, "the tall picture is in each part and in the live tail");
            let max_up = content - h as i32;
            assert!(max_up > 4000, "premise: {content} px of content");
            for up in (0..max_up).step_by(if row.is_some() { 1499 } else { 331 }).chain([1, max_up - 1, max_up]) {
                let mut su = up;
                let (c, px, copied, n) = draw(&mut t, h, &mut su);
                assert_eq!((c, su), (content, up));
                if row.is_some() {
                    // The caret has come along.
                    whole = draw(&mut t, content as usize, &mut 0).1;
                }
                let top = (content - h as i32 - su) as usize;
                let differ = (0..h).find(|&y| px[y * w..][..w] != whole[(top + y) * w..][..w]);
                assert_eq!(differ, None, "row {differ:?} of the view at {su}, read from {row:?}, selected from {from:?}");
                most = most.max(copied);
                assert!(copied <= w * h, "{copied} pixels copied for a view of {}", w * h);
                assert!(n < ops / 2 || ops < 100, "{n} ops for a view, {ops} for all of it");
                assert!(row.is_some() || t.live_laid.as_ref().is_some_and(|l| l.0.blobs.is_empty()), "no picture is held between frames");
            }
        }
        assert!(most >= 64 * h, "premise: a view full of the tall picture, not {most} pixels");
    }

    /// What a frame takes when every cell has a colour of its own, the worst that a program can
    /// write: some words for each cell of the screen, whatever the history holds and wherever the
    /// view is.
    #[test]
    fn a_frame_in_colour_is_held_in_little() {
        use libhalcyon::instrument::{Bundle, Profile};
        let sheet = crate::layout::sheet_for(&Bundle::builtin(Profile::Instrument), 100, 1920);
        let mut gs = GlyphSource::new_vendored(512);
        let (cw, ch, _) = gs.mono_cell();
        for (cols, rows) in [(80usize, 24usize), (160, 50)] {
            let at = |r: usize, c: usize| Cell {
                ch: char::from(b'a' + ((r + c) % 26) as u8),
                fg: 0xFF00_0000 | (((r * 7 + c) % 4000) as u32) << 8,
                bg: 0xFF00_0000 | ((c % 2) as u32 + 1) << 4,
                attrs: 0,
                span: 0,
            };
            let coloured = || {
                let mut t = daylight_tile(cols, rows);
                for r in 0..254 {
                    let row = (0..cols).map(|c| at(r, c)).collect();
                    t.apply(scrolled(&t, vec![false], vec![row]));
                }
                t.apply(Record::CellDiff {
                    changed: (0..rows).flat_map(|r| (0..cols).map(move |c| (r as u16, c as u16, at(r, c)))).collect(),
                    cursor: (0, 0, true),
                    wrapped: vec![false; rows],
                    top_continues: false,
                });
                t
            };
            let (w, h) = (cols * cw as usize, rows * ch as usize);
            let (mut cart, mut px) = (Cartoon::new(), vec![0u32; w * h]);
            // One tile for the glyphs, which are the session's, and one for what a tile's frame takes.
            for (t, counts) in [(&mut coloured(), false), (&mut coloured(), true)] {
                for up in [0, 300, i32::MAX / 2] {
                    let mut su = up;
                    let ((), most, _) = crate::short::peak(|| {
                        t.render_onto(&mut Canvas::onto(&mut cart, &mut px, w), w, h, &mut gs, &sheet, &mut su);
                    });
                    let may = (64 * cols * rows + (128 << 10)) as isize;
                    assert!(!counts || most <= may, "{cols}x{rows}, {up} px up: {most} bytes, not {may}");
                    // Rows land between two frames, and the view keeps its line.
                    let row = |r: usize| (0..cols).map(|c| at(r, c)).collect();
                    t.apply(scrolled(&t, vec![false; 3], (0..3).map(row).collect()));
                    let ((), most, _) = crate::short::peak(|| {
                        t.render_onto(&mut Canvas::onto(&mut cart, &mut px, w), w, h, &mut gs, &sheet, &mut su);
                    });
                    assert!(!counts || most <= may, "{cols}x{rows}, {up} px up, rows landed: {most} bytes, not {may}");
                }
            }
            coloured().render_onto(&mut Canvas::onto(&mut cart, &mut px, w), w, h, &mut gs, &sheet, &mut { i32::MAX / 2 });
            let mut whole = Cartoon::new();
            let mut again = vec![1u32; w * h];
            coloured().render(&mut whole, w, h, &mut gs, &sheet, &mut { i32::MAX / 2 });
            assert!(whole.ops.len() > 2 * cartoon::HELD_OPS, "premise: the list is painted in parts, {} ops", whole.ops.len());
            cartoon::execute(&whole, &gs.packer.store, &whole.blobs, &mut again, w, None);
            assert!(again == px, "painted as it comes, it is the frame of its whole list");
        }
    }

    /// Rows that do not wrap go on past the tile, and objects have a frame: what is held is what shows.
    #[test]
    fn wide_rows_and_objects_in_colour_are_held_in_little() {
        use beacon::wire::{self, Op as BOp};
        use libhalcyon::instrument::{Bundle, Profile};
        let inst = crate::layout::sheet_for(&Bundle::builtin(Profile::Instrument), 100, 1280);
        let (w, h) = (1272usize, 701usize);
        for sheet in [inst, crate::layout::daylight_sheet(100)] {
            for table in [true, false] {
                let mut t = Transcript::new(sheet.theme.terminal);
                let mut b = Vec::new();
                wire::open(&mut b, BOp::Zone, &[("k", "output")]);
                if table {
                    wire::open(&mut b, BOp::Table, &[("cols", "l")]);
                } else {
                    wire::open(&mut b, BOp::Pre, &[]);
                }
                for _ in 0..12 {
                    if table {
                        wire::open(&mut b, BOp::Row, &[]);
                        wire::open(&mut b, BOp::Cell, &[]);
                    }
                    wire::open(&mut b, BOp::Obj, &[("type", "path"), ("ref", "/x")]);
                    for c in 0..4000 {
                        b.extend_from_slice(alloc::format!("\x1b[3{}mi", 1 + c % 2).as_bytes());
                    }
                    wire::close(&mut b, BOp::Obj);
                    if table {
                        wire::close(&mut b, BOp::Cell);
                        wire::close(&mut b, BOp::Row);
                    }
                    b.extend_from_slice(b"\n");
                }
                wire::close(&mut b, if table { BOp::Table } else { BOp::Pre });
                wire::close(&mut b, BOp::Zone);
                t.feed(&b);
                let mut gs = GlyphSource::new_vendored(512);
                let (mut rows, mut most) = (0, 0);
                for block in t.frozen_blocks().iter().chain([t.open_block()]) {
                    let whole = layout_block(block, i32::MAX / 4, &sheet, &mut gs);
                    let (laid, peak, _) = crate::short::peak(|| layout_block(block, w as i32, &sheet, &mut gs));
                    if table || sheet.flow == crate::layout::Flow::PerLine {
                        assert_eq!(laid.height, whole.height, "what is not kept counts");
                    }
                    rows += laid.lines.iter().filter(|l| l.segs.len() > 80).count();
                    most = most.max(peak);
                    let mut px = [vec![0u32; w * h], vec![0u32; w * h]];
                    for (laid, px) in [&whole, &laid].into_iter().zip(&mut px) {
                        let mut cart = Cartoon::new();
                        let mut to = Canvas::onto(&mut cart, px, w);
                        crate::layout::paint_block(&mut to, laid, 0, &mut gs);
                        to.paint(&gs.packer.store);
                    }
                    // The ground of a `pre` ends at the margin, and under Instrument its rows do too.
                    let cut = !table && sheet.flow == crate::layout::Flow::Fractional;
                    let upto = if table { w } else { w - sheet.pad_x as usize };
                    let differ = (0..w * h).find(|&p| p % w < upto && px[0][p] != px[1][p]).map(|p| (p / w, p % w));
                    assert!(differ.is_none() || cut, "the same shows (table {table}), but at {differ:?}");
                }
                assert!(rows >= 8, "premise: {rows} rows (table {table}, {:?})", sheet.flow);
                assert!(most <= 12 * 400 * 60 + (96 << 10), "table {table}: {most} bytes");
            }
        }
    }

    /// The ballast is what a frame takes (`ballast::bytes_for`), whatever the letters and however often
    /// they change what they wear.
    #[test]
    fn a_view_of_narrow_letters_fits_the_ballast() {
        use beacon::wire::{self, Op as BOp};
        use libhalcyon::instrument::{Bundle, Profile};
        let inst = crate::layout::sheet_for(&Bundle::builtin(Profile::Instrument), 100, 1280);
        let (w, h) = (1272usize, 360usize);
        let may = (w * h / 2 * 3) as isize;
        let (mut most, mut full) = (0, 0);
        for sheet in [inst, crate::layout::daylight_sheet(100)] {
            for ch in ['\u{ad}', '\u{200b}', '\u{200a}', '\u{2009}', '\u{2044}', 'i', ' '] {
                for wears in [["\x1b[31m", "\x1b[32m"], ["\x1b[1m", "\x1b[0m"]] {
                    for kind in ["raw", "prose", "pre", "table"] {
                        let mut b = Vec::new();
                        wire::open(&mut b, BOp::Zone, &[("k", "output")]);
                        match kind {
                            "table" => wire::open(&mut b, BOp::Table, &[("cols", "l")]),
                            "pre" => wire::open(&mut b, BOp::Pre, &[]),
                            _ => {}
                        }
                        for _ in 0..24 {
                            match kind {
                                "table" => {
                                    wire::open(&mut b, BOp::Row, &[]);
                                    wire::open(&mut b, BOp::Cell, &[]);
                                }
                                "prose" => {
                                    wire::open(&mut b, BOp::Em, &[("class", "strong")]);
                                    b.extend_from_slice(b"p");
                                    wire::close(&mut b, BOp::Em);
                                }
                                _ => {}
                            }
                            for c in 0..700 {
                                b.extend_from_slice(alloc::format!("{}{ch}", wears[c % 2]).as_bytes());
                            }
                            b.extend_from_slice(b"\x1b[0mx");
                            if kind == "table" {
                                wire::close(&mut b, BOp::Cell);
                                wire::close(&mut b, BOp::Row);
                            }
                            b.extend_from_slice(b"\n");
                        }
                        match kind {
                            "table" => wire::close(&mut b, BOp::Table),
                            "pre" => wire::close(&mut b, BOp::Pre),
                            _ => {}
                        }
                        wire::close(&mut b, BOp::Zone);
                        let mut t = Transcript::new(sheet.theme.terminal);
                        t.feed(&b);
                        let mut gs = GlyphSource::new_vendored(512);
                        let block = t.frozen_blocks().iter().find(|b| !b.items.is_empty()).expect("the lines");
                        let end = crate::layout::layout_view(block, w as i32, &sheet, &mut gs, None, View::NONE, None).height;
                        let view = View::Rows(end - h as i32, end);
                        let (laid, took, _) = crate::short::peak(|| {
                            crate::layout::layout_view(block, w as i32, &sheet, &mut gs, None, view, None)
                        });
                        assert!(took <= may, "{kind} of {ch:?} with {:?}: {took} bytes, not {may}", wears[0]);
                        most = most.max(took);
                        full += usize::from(laid.lines.iter().any(|l| l.segs.len() > 150));
                    }
                }
            }
        }
        assert!(most > may / 8 && full > 20, "premise: {most} bytes, {full} with a line of many runs");
    }

    /// Letters of no width beside the others: each column has its place, a click finds the letter that
    /// shows there, and what shows is what shows without them.
    #[test]
    fn a_letter_without_width_belongs_to_the_one_before_it() {
        use beacon::wire::{self, Op as BOp};
        let sheet = crate::layout::sheet_for(
            &libhalcyon::instrument::Bundle::builtin(libhalcyon::instrument::Profile::Instrument),
            100,
            1280,
        );
        let mut gs = GlyphSource::new_vendored(512);
        let mut laid = |text: &str| {
            let mut b = Vec::new();
            wire::open(&mut b, BOp::Zone, &[("k", "output")]);
            wire::open(&mut b, BOp::Em, &[("class", "strong")]);
            b.extend_from_slice(b"nn ");
            wire::close(&mut b, BOp::Em);
            b.extend_from_slice(text.as_bytes());
            b.extend_from_slice(b"\n");
            wire::close(&mut b, BOp::Zone);
            let mut t = Transcript::new(sheet.theme.terminal);
            t.feed(&b);
            let block = t.frozen_blocks().iter().find(|b| !b.items.is_empty()).expect("the line");
            layout_block(block, 200, &sheet, &mut gs)
        };
        let many = "\u{ad}".repeat(600);
        for text in [
            "nnn\u{ad}nnn nnn",
            "\u{ad}nnn nnn",
            "nnn\u{ad}",
            &alloc::format!("nn{many}nn nnn"),
            &alloc::format!("{many}nn"),
            "nnnn nnnn nnnn nnnn \u{ad}\u{ad}nnnn nnnn nnnn nnnn \u{ad}nnnn nnnn",
            "nnnnnnnnnnnnnnnnnnnn\u{ad}nnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnn",
        ] {
            let chars: Vec<char> = "nn ".chars().chain(text.chars()).collect();
            let (with, without) = (laid(text), laid(&text.replace('\u{ad}', "")));
            let shown = |l: &LaidBlock| -> Vec<(i32, i32, char)> {
                let mut out = Vec::new();
                for line in &l.lines {
                    for s in &line.segs {
                        let mut pen = s.x;
                        for g in line.glyphs_of(s) {
                            if g.ch != ' ' {
                                out.push((line.y, pen, g.ch));
                            }
                            pen += g.advance;
                        }
                    }
                }
                out
            };
            assert_eq!(shown(&with), shown(&without), "{:?}", text.get(..12));
            let held: usize = with.lines.iter().map(|l| l.glyphs.len()).sum();
            assert!(held <= text.replace('\u{ad}', "").len() + 3 + 8, "{held} glyphs held");
            for (col, &ch) in chars.iter().enumerate() {
                let line = with.lines.iter().find(|l| l.cols().contains(&col)).unwrap_or_else(|| panic!("column {col} of {}", chars.len()));
                let x = line.x_of(col).expect("it has a place");
                if ch != '\u{ad}' && ch != ' ' {
                    assert_eq!(col_at_x(line, x), Some(col), "the click on column {col}");
                }
            }
        }
    }

    /// A row of the screen that is right of the tile, on a line that does not wrap, is still a row.
    #[test]
    fn a_row_right_of_the_tile_has_its_place() {
        use beacon::wire::{self, Op as BOp};
        let sheet = crate::layout::daylight_sheet(100);
        let mut b = Vec::new();
        wire::open(&mut b, BOp::Zone, &[("k", "output")]);
        wire::open(&mut b, BOp::Table, &[("cols", "l")]);
        wire::open(&mut b, BOp::Row, &[]);
        wire::open(&mut b, BOp::Cell, &[]);
        b.extend_from_slice("n".repeat(300).as_bytes());
        wire::close(&mut b, BOp::Cell);
        wire::close(&mut b, BOp::Row);
        b.extend_from_slice(b"\n");
        wire::close(&mut b, BOp::Table);
        wire::close(&mut b, BOp::Zone);
        let mut t = Transcript::new(sheet.theme.terminal);
        t.feed(&b);
        let block = t.frozen_blocks().iter().find(|b| !b.items.is_empty()).expect("the table");
        let laid = layout_block(block, 300, &sheet, &mut GlyphSource::new_vendored(512));
        let line = laid.lines.iter().find(|l| !l.segs.is_empty()).expect("its row");
        let from = line.cols().start;
        let (x, y, _) = crate::layout::caret_in_block(&laid, line.src_item, line.src_row, from + 250, &sheet);
        assert_eq!((x, y), (300, line.y), "a caret there is at the edge");
    }

    /// A label over a full store is whole: what waits is painted first, and the store begun anew.
    #[test]
    fn a_label_over_a_full_store_is_whole() {
        let (w, h) = (300usize, 60usize);
        let mut labels = Vec::new();
        for full in [false, true] {
            crate::short::without_spare(|| {
                let mut gs = GlyphSource::new_vendored(512);
                while full && !gs.crowded() {
                    let cp = 0x4E00 + gs.packer.store.glyphs.len() as u32;
                    let _ = gs.glyph(FACE_BODY, 64.0, char::from_u32(cp).unwrap());
                }
                let (mut cart, mut px) = (Cartoon::new(), vec![0u32; w * h]);
                let mut to = Canvas::onto(&mut cart, &mut px, w);
                let wide = paint_text(&mut to, &mut gs, 24.0, "Whole label", (5, 40), 0xFFFF_FFFF);
                to.paint(&gs.packer.store);
                assert_eq!(gs.gen(), u32::from(full));
                labels.push((wide, px));
            });
        }
        assert!(labels[0].1.iter().any(|&p| p != 0) && labels[0] == labels[1], "the label lacks something");
    }

    /// More glyphs in a frame than the store has room for: it is begun anew on the way, and nothing is blank.
    #[test]
    fn a_frame_with_one_page_of_glyphs_is_the_whole_frame() {
        let sheet = crate::layout::daylight_sheet(200);
        let (cols, rows) = (100usize, 40usize);
        let mut t = daylight_tile(cols, rows);
        let at = |r: usize, c: usize| cell(char::from_u32(0x4E00 + (r * cols + c) as u32).unwrap());
        for r in 0..rows {
            t.apply(scrolled(&t, vec![false], vec![(0..cols).map(|c| at(r, c)).collect()]));
        }
        let (w, h) = (1600usize, 1000usize);
        let mut frames = Vec::new();
        for spare in [true, false] {
            let mut gs = GlyphSource::new_vendored(512);
            gs.set_scale(200);
            let (mut cart, mut px) = (Cartoon::new(), vec![0u32; w * h]);
            let mut draw = || {
                t.render_onto(&mut Canvas::onto(&mut cart, &mut px, w), w, h, &mut gs, &sheet, &mut 0);
            };
            if spare { draw() } else { crate::short::without_spare(draw) }
            let pages = gs.packer.store.pages.len();
            assert!(if spare { pages > 1 && gs.gen() == 1 } else { pages == 1 && gs.gen() > 2 }, "{pages} pages, store {}", gs.gen());
            frames.push(px);
        }
        assert!(frames[0] == frames[1], "the frame lacks something");
    }

    #[test]
    fn forget_history_keeps_the_image_an_open_obj_names() {
        // An obj span still open at the chord survives it (what is written
        // next is the running command's), and so does the image it names --
        // even when no ring slot names it any more: a nested obj's frames
        // turned over the slot of the frame that opened it.
        use crate::transcript::SPAN_MAP_ENTRIES;
        let mut t = daylight_tile(40, 2);
        t.apply(osc(1, "zone;k=output"));
        t.apply(osc(2, &alloc::format!("obj;type=inline-image;ref={:032x}", 0xeu128)));
        t.apply(osc(3, "obj;type=path;ref=/inner"));
        t.apply(osc(2 + SPAN_MAP_ENTRIES as u32, "em;class=dim"));
        let open = t.scrollback.open_block().id;
        assert!(
            !t.spans.named().contains(&(open, 1)),
            "premise: no ring slot names the image's obj"
        );
        assert!(t.place_image(0xe, 1, 1, vec![1]));
        t.forget_history();
        assert!(t.media.contains(0xe), "the open obj keeps its image");
    }

    const T_NS: u64 = 5_000_000_000;

    #[test]
    fn the_frame_records_open_and_close_the_hold_and_an_exit_cuts_it() {
        let mut t = tile();
        assert!(!t.hold.holds(T_NS), "no frame, no hold");
        t.apply(Record::Control(Control::SyncBegin));
        assert!(t.hold.holds(T_NS));
        t.apply(Record::Control(Control::SyncEnd));
        assert!(!t.hold.holds(T_NS + 1));
        assert_eq!(t.hold.painted(), vt::Held::UntilClose(1));
        t.apply(Record::Control(Control::SyncBegin));
        assert!(t.hold.holds(T_NS + 2));
        t.apply(Record::Control(Control::Exit(0)));
        assert!(!t.hold.holds(T_NS + 3), "the program's exit ends its frame");
        assert_eq!(
            t.hold.painted(),
            vt::Held::Cut(1),
            "cut short, never shown whole"
        );
    }

    /// FL-1 across every link, in lantern's shape: the slide's frame reaches
    /// the tile in two reads of the pipe, as the session reads it. The blank
    /// the first read leaves is held, never painted; the close lets the
    /// slide through.
    #[test]
    fn a_slide_split_across_two_reads_is_held_until_its_close() {
        let mut v = vt::Vt::new(20, 4);
        v.set_capture_events(true);
        let mut p = kaua_term::Producer::new(&v);
        let mut t = Tile::new(20, 4, libhalcyon::theme::daylight_palette());
        seam_step(&mut t, &mut p, &mut v, b"% lantern deck\r\n");
        let mut recs = Vec::new();
        p.feed(
            &mut v,
            b"\x1b[?2026h\x1b[0m\x1b[H\x1b[2Jslide one\x1b[?2026l",
            &mut recs,
        );
        let mut wire = Vec::new();
        let mut cut = 0;
        for r in &recs {
            kaua_term::wire::encode_record(r, &mut wire);
            if *r == Record::Control(Control::ScreenErased) {
                cut = wire.len();
            }
        }
        assert!(
            cut > 0 && cut < wire.len(),
            "the read ends inside the frame"
        );
        let mut dec = kaua_term::wire::FrameDecoder::new();
        let mut read = |t: &mut Tile, bytes: &[u8]| {
            dec.push(bytes);
            while let Some(f) = dec.next_frame() {
                let (tag, payload) = f.expect("the producer's frames decode");
                t.apply(kaua_term::wire::parse_record(tag, &payload).expect("and parse"));
            }
        };
        read(&mut t, &wire[..cut]);
        assert_eq!(
            grid_text(&t, 0).trim_end(),
            "",
            "the first read leaves the blank"
        );
        assert!(t.hold.holds(T_NS), "and the paint waits");
        read(&mut t, &wire[cut..]);
        assert_eq!(grid_text(&t, 0).trim_end(), "slide one");
        assert!(!t.hold.holds(T_NS + 1), "the close lets the slide through");
        assert_eq!(t.hold.painted(), vt::Held::UntilClose(1));
    }

    /// What a cart paints: its ops, and the glyphs they draw.
    fn said(c: &Cartoon) -> (u64, Vec<u32>) {
        (cart_fingerprint(c), c.runs.iter().map(|g| g.glyph).collect())
    }

    /// What a view `w` wide and `h` high shows of it. A line that holds the view is
    /// laid whole, also what of it is above the view.
    fn seen(c: &Cartoon, gs: &GlyphSource, w: usize, h: usize) -> Vec<u32> {
        let mut px = vec![0u32; w * h];
        cartoon::execute(c, &gs.packer.store, &c.blobs, &mut px, w, None);
        px
    }

    /// The boxes a cart fills in `color`, in order.
    fn filled(c: &Cartoon, color: u32) -> Vec<(i32, i32, i32, i32)> {
        c.ops
            .iter()
            .filter_map(|o| match *o {
                Op::Rect { x, y, w, h, color: k } if k == color => Some((x, y, w as i32, h as i32)),
                _ => None,
            })
            .collect()
    }

    fn mode_fill(m: crate::modeview::DisplayMode, sheet: &Sheet) -> u32 {
        m.colors(&sheet.theme).0
    }

    /// Escape, or any other key, as the session gives it to a tile.
    fn press(t: &mut Tile, keys: &str, sheet: &Sheet, gs: &mut GlyphSource) -> Act {
        let mut act = Act::Nothing;
        for c in keys.chars() {
            let key = (0, c as u32, crate::input::held(c), 1);
            assert!(t.modal_key(key.0, key.1, key.2, key.3), "{c:?} is the transcript's");
            if t.insp().is_none() {
                t.inspect();
            } else {
                act = t.inspect_key(key, 5, sheet, gs);
            }
        }
        act
    }

    fn sheets() -> [Sheet; 2] {
        [crate::layout::daylight_sheet(100), inst_sheet()]
    }

    #[test]
    fn escape_changes_nothing_on_the_screen_but_the_caret() {
        for sheet in sheets().iter() {
            for clear in [false, true] {
                let mut gs = GlyphSource::new_vendored(512);
                let (cw, ch, _) = gs.mono_cell();
                let (w, h) = ((20 * cw) as usize, (12 * ch) as usize);
                let (mut t, mut p, mut v) = seam_tile(20, 6, b"one\r\ntwo\r\nthree\r\nfour\r\nfive\r\nsix\r\nseven\r\n");
                if clear {
                    seam_step(&mut t, &mut p, &mut v, b"\x1b[H\x1b[2J");
                }
                seam_step(&mut t, &mut p, &mut v, b"$ a");
                let (mut a, mut b) = (Cartoon::new(), Cartoon::new());
                let (mut su, normal) = (0, mode_fill(crate::modeview::DisplayMode::Normal, sheet));
                let before = t.render(&mut a, w, h, &mut gs, sheet, &mut su);
                let frame = t.frame.clone();
                assert!(filled(&a, normal).iter().all(|r| r.2 == sheet.mark_w), "premise: no block");
                press(&mut t, "\x1b", sheet, &mut gs);
                assert_eq!(t.render(&mut b, w, h, &mut gs, sheet, &mut su), before);
                assert_eq!((view(&t).frame.clone(), su), (frame, 0));
                // The one is the other with the bar gone and a block over the
                // blank after the prompt.
                let bar = a.ops.iter().position(|o| {
                    matches!(o, Op::Rect { w, color, .. } if *w == sheet.mark_w as u32 && *color == sheet.accent)
                });
                let block = b.ops.iter().position(|o| matches!(o, Op::Rect { color, .. } if *color == normal));
                let (bar, block) = (bar.expect("the program's caret"), block.expect("the reader's"));
                let (Op::Rect { x, y, .. }, Op::Rect { x: bx, y: by, w: bw, h: bh, .. }) = (a.ops.remove(bar), b.ops.remove(block)) else {
                    unreachable!()
                };
                assert_eq!((bx, by), (x, y), "in the same place");
                assert!(bw > sheet.mark_w as u32 && bh > 0);
                assert_eq!(said(&a), said(&b), "clear {clear}");
                // And back.
                t.leave_inspection();
                let (mut c, mut d) = (Cartoon::new(), Cartoon::new());
                t.render(&mut c, w, h, &mut gs, sheet, &mut su);
                assert_eq!(c.ops.len(), a.ops.len() + 1);
                t.leave_inspection();
                t.render(&mut d, w, h, &mut gs, sheet, &mut su);
                assert_eq!(said(&c), said(&d));
            }
        }
    }

    #[test]
    fn nothing_that_reaches_a_tile_moves_what_its_reader_sees() {
        for sheet in sheets().iter() {
            let mut gs = GlyphSource::new_vendored(512);
            let (cw, ch, _) = gs.mono_cell();
            let (w, h) = ((12 * cw) as usize, (8 * ch) as usize);
            let (mut t, mut p, mut v) = seam_tile(12, 4, b"");
            for i in 0..9 {
                seam_step(&mut t, &mut p, &mut v, alloc::format!("line {i} is longer than one row\r\n").as_bytes());
            }
            seam_step(&mut t, &mut p, &mut v, b"$ typed");
            // Up into the history, and a selection down from there.
            press(&mut t, "\x1b7kv2jw", sheet, &mut gs);
            let mut su = 0;
            let mut look = |t: &mut Tile| {
                let mut c = Cartoon::new();
                let content = t.render(&mut c, w, h, &mut gs, sheet, &mut su);
                let i = t.insp().expect("inspected");
                (seen(&c, &gs, w, h), content, su, i.caret(), i.yank(&view(t).scrollback))
            };
            let was = look(&mut t);
            assert!(was.4.contains('\n') && was.4.contains("longer"), "premise: {:?}", was.4);
            let mut same = |t: &mut Tile, what: &str| {
                let now = look(t);
                assert_eq!((now.1, now.2, now.3, &now.4), (was.1, was.2, was.3, &was.4), "{what}");
                assert!(now.0 == was.0, "{what}: the picture");
            };
            seam_step(&mut t, &mut p, &mut v, b"\r\nmore\r\nand more\r\nand yet more\r\nto the end\r\n");
            same(&mut t, "output");
            // A zone of its own: the block open at Escape freezes, and is
            // still shown from the copy, once.
            seam_step(&mut t, &mut p, &mut v, b"\x1b]1936;v1;zone;k=output\x1b\\zoned\r\n\x1b]1936;v1;/zone\x1b\\");
            same(&mut t, "a zone");
            for (c, r) in [(5, 4), (5, 2), (12, 9), (12, 4)] {
                t.resize(c, r);
                same(&mut t, "the grid resized");
                seam_send(&mut t, seam_resized(&mut p, &mut v, c, r));
                same(&mut t, "and repainted");
            }
            seam_step(&mut t, &mut p, &mut v, b"\x1b[?1049h\x1b[2Jan app\x1b[?25l");
            assert_eq!(t.mode, ScreenMode::AltScreen);
            same(&mut t, "an app on the alternate screen");
            seam_step(&mut t, &mut p, &mut v, b"\x1b[?1049l\x1b[H\x1b[2Jcleared");
            same(&mut t, "gone again, and the screen cleared");
            assert!(t.scrollback.inject_image(2, 2, vec![0; 4]));
            same(&mut t, "an image placed");
            t.apply(Record::Control(Control::Exit(3)));
            t.fate = crate::chrome::Fate::Ended(3);
            same(&mut t, "the program ended");
            // All of it was only waiting.
            t.leave_inspection();
            let text = grid_text(&t, 0);
            assert!(text.starts_with("cleared"), "{text:?}");
            let blocks = t.scrollback.frozen_blocks().iter().chain(Some(t.scrollback.open_block()));
            assert!(blocks.flat_map(|b| b.items.iter()).any(|i| matches!(i, Item::Line(l) if l.cells.iter().map(|c| c.ch).collect::<String>().starts_with("and yet more"))));
        }
    }

    #[test]
    fn a_reader_begins_on_the_character_the_program_is_on() {
        // A line longer than the screen is wide, a `pre` with another, and a
        // table: no two characters are the same, so each says where it is.
        let body = b"\x1b]1936;v1;zone;k=output\x1b\\abcdefghijk\r\n\x1b]1936;v1;pre\x1b\\lmnLMNOPQRS\r\nopq\r\n\x1b]1936;v1;/pre\x1b\\\x1b]1936;v1;table;cols=ll\x1b\\\x1b]1936;v1;row\x1b\\\x1b]1936;v1;cell\x1b\\rs\x1b]1936;v1;/cell\x1b\\  \x1b]1936;v1;cell\x1b\\tu\x1b]1936;v1;/cell\x1b\\\x1b]1936;v1;/row\x1b\\\r\n\x1b]1936;v1;row\x1b\\\x1b]1936;v1;cell\x1b\\vw\x1b]1936;v1;/cell\x1b\\  \x1b]1936;v1;cell\x1b\\xy\x1b]1936;v1;/cell\x1b\\\x1b]1936;v1;/row\x1b\\\r\n\x1b]1936;v1;/table\x1b\\\x1b]1936;v1;/zone\x1b\\z";
        let (mut t, mut p, mut v) = seam_tile(8, 9, body);
        let mut seen = String::new();
        for r in 0..9 {
            for (c, ch) in grid_text(&t, r).chars().enumerate().filter(|c| c.1 != ' ') {
                seam_step(&mut t, &mut p, &mut v, alloc::format!("\x1b[{};{}H", r + 1, c + 1).as_bytes());
                t.inspect();
                t.insp_mut().unwrap().toggle_select();
                assert_eq!(t.insp().unwrap().yank(&view(&t).scrollback), String::from(ch), "row {r} column {c}");
                t.leave_inspection();
                seen.push(ch);
            }
        }
        assert_eq!(seen, "abcdefghijklmnLMNOPQRSopqrstuvwxyz", "premise: all of it is on the grid");
    }

    #[test]
    fn what_opens_after_entry_does_not_space_what_is_shown() {
        // The gap after a block depends on its kind and the next one's.
        let zone = |k: &str, n: usize| {
            let mut z = alloc::format!("\x1b]1936;v1;zone;k={k}\x1b\\");
            for i in 0..n {
                z += &alloc::format!("{k} {i}\r\n");
            }
            z + "\x1b]1936;v1;/zone\x1b\\"
        };
        for sheet in sheets().iter() {
            let mut gs = GlyphSource::new_vendored(512);
            for (a, b, c) in [("prompt", "output", "prompt"), ("output", "prompt", "output"), ("prompt", "prompt", "output"), ("output", "output", "prompt")] {
                for cut in [None, Some(0), Some(1), Some(4)] {
                    let (mut t, mut p, mut v) = seam_tile(20, 2, zone(a, 3).as_bytes());
                    // So many lines of the next zone, which is not over, or no zone yet.
                    if let Some(n) = cut {
                        let mut open = zone(b, n);
                        open.truncate(open.len() - "\x1b]1936;v1;/zone\x1b\\".len());
                        seam_step(&mut t, &mut p, &mut v, open.as_bytes());
                    }
                    t.inspect();
                    let mut su = 0;
                    let mut look = |t: &mut Tile| {
                        let mut cart = Cartoon::new();
                        let h = t.render(&mut cart, 400, 400, &mut gs, sheet, &mut su);
                        (h, said(&cart))
                    };
                    let was = look(&mut t);
                    for z in [c, a, b, c] {
                        if cut.is_some() {
                            seam_step(&mut t, &mut p, &mut v, b"\x1b]1936;v1;/zone\x1b\\");
                        }
                        seam_step(&mut t, &mut p, &mut v, zone(z, 3).as_bytes());
                        assert_eq!(look(&mut t), was, "{a}, {cut:?} of {b}, then {z}");
                    }
                }
            }
        }
    }

    #[test]
    fn every_displayed_line_is_stepped_on_and_brought_into_view() {
        for sheet in sheets().iter() {
            let mut gs = GlyphSource::new_vendored(512);
            let mut keys = GlyphSource::new_vendored(512);
            let (cw, ch, _) = gs.mono_cell();
            let (w, h) = ((14 * cw) as usize, (5 * ch) as usize);
            let (mut t, mut p, mut v) = seam_tile(14, 3, b"");
            for i in 0..6 {
                let kind = ["prompt", "output"][i % 2];
                let zone = alloc::format!("\x1b]1936;v1;zone;k={kind}\x1b\\{i} is wider than the tile, twice over\r\nshort\r\n\x1b]1936;v1;/zone\x1b\\");
                seam_step(&mut t, &mut p, &mut v, zone.as_bytes());
            }
            seam_step(&mut t, &mut p, &mut v, b"\x1b]1936;v1;zone;k=output\x1b\\");
            for i in 0..5 {
                seam_step(&mut t, &mut p, &mut v, alloc::format!("open {i} is wider than the tile, too\r\n").as_bytes());
            }
            assert!(t.scrollback.frozen_blocks().len() >= 6, "premise: a history");
            assert!(t.scrollback.open_block().flat_rows() > 2, "premise: and a block still open");
            press(&mut t, "\x1b", sheet, &mut keys);
            let normal = mode_fill(crate::modeview::DisplayMode::Normal, sheet);
            let mut su = 0;
            // Where the caret is painted, from the top of the whole text. The view opens at
            // the text's end, where the page's margin may leave no room for a whole line.
            let mut opened = false;
            let mut at = |t: &mut Tile| {
                let mut cart = Cartoon::new();
                let content = t.render(&mut cart, w, h, &mut gs, sheet, &mut su);
                let f = filled(&cart, normal);
                let i = t.insp().unwrap();
                assert_eq!(f.len(), 1, "one caret: {f:?} at {:?}", i.caret());
                if i.yank(&view(t).scrollback).is_empty() {
                    assert!(f[0].2 > 2 * sheet.mark_w, "no bar of the insert mode: {f:?}");
                }
                let (top, end) = (f[0].1, f[0].1 + f[0].3);
                assert!(end > 0 && top < h as i32, "seen: {f:?}");
                assert!(!core::mem::replace(&mut opened, true) || top >= 0 && end <= h as i32, "in view: {f:?}");
                content - h as i32 - su + top
            };
            let mut up = alloc::vec![at(&mut t)];
            loop {
                press(&mut t, "k", sheet, &mut keys);
                let y = at(&mut t);
                if y == *up.last().unwrap() {
                    break;
                }
                assert!(y < *up.last().unwrap(), "up means up");
                up.push(y);
            }
            assert_eq!(t.insp().unwrap().caret().0, 0, "all the way");
            assert!(up.len() > t.insp().unwrap().row_count() + 10, "premise: rows of several lines");
            for y in up.iter().rev().skip(1) {
                press(&mut t, "j", sheet, &mut keys);
                assert_eq!(at(&mut t), *y, "and down the same way");
            }
        }
    }

    #[test]
    fn a_tile_does_what_each_key_of_its_reader_asks() {
        let sheet = &inst_sheet();
        let mut gs = GlyphSource::new_vendored(512);
        let mut text = String::new();
        for i in 0..40 {
            text += &alloc::format!("line {i}\r\n");
        }
        let (mut t, ..) = seam_tile(20, 4, text.as_bytes());
        let mut after = |keys: &str| {
            t.leave_inspection();
            press(&mut t, "\x1b", sheet, &mut gs);
            press(&mut t, keys, sheet, &mut gs);
            let i = t.insp().unwrap();
            (i.caret(), i.selection())
        };
        // Half a page is what the host says: five lines here.
        assert_eq!(after("\x15"), after("5k"));
        assert_eq!(after("gg\x04"), ((5, 0), None));
        assert_eq!(after("7G"), ((6, 0), None));
        assert_eq!(after("ggvj"), ((1, 0), Some(((0, 0), (1, 0)))));
        assert_eq!(after("ggvj\x1b"), ((1, 0), None));
    }

    #[test]
    fn a_key_goes_from_what_is_left_when_its_place_went() {
        let sheet = &inst_sheet();
        let mut gs = GlyphSource::new_vendored(512);
        let (mut t, mut p, mut v) = seam_tile(20, 3, b"");
        let mut zones = |t: &mut Tile, n: usize| {
            for i in 0..n {
                let zone = alloc::format!("\x1b]1936;v1;zone;k=output\x1b\\output {i}\r\n\x1b]1936;v1;/zone\x1b\\");
                seam_step(t, &mut p, &mut v, zone.as_bytes());
            }
        };
        zones(&mut t, 40);
        t.scrollback.set_max_cost(t.scrollback.stored_cost() * 2);
        press(&mut t, "\x1bgg", sheet, &mut gs);
        zones(&mut t, 50);
        let i = t.insp().unwrap();
        let gone = (0..i.row_count()).take_while(|&r| i.place(&view(&t).scrollback, r).is_none()).count();
        assert!(gone > 2 && gone + 2 < i.row_count(), "premise: {gone} of {}", i.row_count());
        // No frame since: the key is the first to notice.
        press(&mut t, "j", sheet, &mut gs);
        assert_eq!(t.insp().unwrap().caret(), (gone + 1, 0));
    }

    #[test]
    fn a_search_given_up_leaves_the_screen_as_it_was() {
        for sheet in sheets().iter() {
            let mut gs = GlyphSource::new_vendored(512);
            let (mut t, mut p, mut v) = seam_tile(20, 4, b"");
            for i in 0..60 {
                seam_step(&mut t, &mut p, &mut v, alloc::format!("line {i}\r\n").as_bytes());
            }
            let mut su = 0;
            let mut keys = GlyphSource::new_vendored(64);
            let mut look = |t: &mut Tile| {
                let mut c = Cartoon::new();
                t.render(&mut c, 400, 200, &mut gs, sheet, &mut su);
                (seen(&c, &gs, 400, 200), su)
            };
            let mut type_in = |t: &mut Tile, s: &str| {
                press(t, s, sheet, &mut keys);
                assert!(t.insp().unwrap().searching() == t.search(), "a history this short is one slice");
            };
            type_in(&mut t, "\x1b");
            look(&mut t);
            // Up into the history, the caret not at the view's edge.
            type_in(&mut t, "30k");
            look(&mut t);
            type_in(&mut t, "3j");
            let was = look(&mut t);
            assert!(was.1 > 0, "premise: scrolled");
            for text in ["/line 2", "/line 59", "/zz", "/line 3\x7f\x7f\x7f\x7f\x7f\x7f"] {
                type_in(&mut t, text);
                let there = look(&mut t);
                assert_eq!(there == was, text.len() > 8 || text == "/zz", "{text:?}");
                type_in(&mut t, "\x1b");
                assert!(look(&mut t) == was, "{text:?}");
            }
            // One accepted outlives the inspection.
            type_in(&mut t, "/line 7\r");
            let row = t.insp().unwrap().caret().0;
            t.leave_inspection();
            assert!(!t.search(), "no reader, no search");
            type_in(&mut t, "\x1bn");
            assert_eq!(t.insp().unwrap().caret().0, row);
        }
    }

    /// The keys go to an object that the tile's edge has cut off, and its menu opens on
    /// the tile.
    #[test]
    fn an_object_right_of_the_tile_is_at_its_edge() {
        let z = |b: &str| alloc::format!("\x1b]1936;v1;{b}\x1b\\");
        let far = z("zone;k=output") + &z("pre") + &"far ".repeat(20) + &z("obj;type=path;ref=/f") + "file" + &z("/obj") + "\r\n" + &z("/pre") + &z("/zone");
        for sheet in sheets().iter() {
            let mut d = Desk::new(sheet, 120, 4, (200, 300), far.as_bytes());
            d.keys("\x1bgg]o");
            assert_eq!(d.caret(), (0, 80), "premise: the caret is on it");
            let ((x, ..), _, to) = d.t.object_at_caret(sheet, &mut d.gs).expect("it has a place");
            let edge = view(&d.t).painted.width;
            assert!(&*to == "/f" && x <= edge && x > edge - 60, "{to} at {x} of {edge}");
            // A table's second column, which the first pushes off the tile.
            let row = |a: &str, to: &str| {
                z("row") + &z("cell") + a + &z("/cell") + "  " + &z("cell") + &z(&alloc::format!("obj;type=path;ref={to}")) + "there" + &z("/obj") + &z("/cell") + &z("/row") + "\r\n"
            };
            let wide = "a much longer cell, which keeps the second column away from the first";
            let table = z("zone;k=output") + &z("table;cols=ll") + &row("short", "/a") + &row(wide, "/b") + &z("/table") + &z("/zone");
            let mut d = Desk::new(sheet, 120, 4, (200, 300), table.as_bytes());
            d.keys("\x1bgg");
            let mut tops = Vec::new();
            for want in ["/a", "/b"] {
                d.keys("]o");
                let ((x, y, w, _), _, to) = d.t.object_at_caret(sheet, &mut d.gs).expect("it has a place");
                let edge = view(&d.t).painted.width;
                assert!(&*to == want && x <= edge && x > edge - 60 && w <= 1, "{to} at {x} of {edge}, {w} wide");
                tops.push(y);
            }
            assert!(tops[0] < tops[1], "each on its own row: {tops:?}");
        }
    }

    #[test]
    fn a_reader_s_caret_does_not_blink() {
        for inst in [false, true] {
            let (mut t, ..) = seam_tile(8, 4, b"$ ");
            assert!(t.set_caret_on(false, inst) && t.set_caret_on(true, inst), "premise: the program's does");
            t.inspect();
            assert!(!t.set_caret_on(false, inst) && !t.set_caret_on(true, inst));
        }
    }

    #[test]
    fn an_ended_tile_is_inspected_with_the_line_that_says_so() {
        let sheet = &inst_sheet();
        let mut gs = GlyphSource::new_vendored(512);
        let (mut t, ..) = seam_tile(12, 4, b"bye");
        let mut height = |t: &mut Tile| t.render(&mut Cartoon::new(), 400, 300, &mut gs, sheet, &mut 0);
        let live = height(&mut t);
        t.inspect();
        t.apply(Record::Control(Control::Exit(0)));
        t.fate = crate::chrome::Fate::Ended(0);
        assert_eq!(height(&mut t), live, "it ended behind the reader's back");
        t.leave_inspection();
        let ended = height(&mut t);
        assert!(ended > live, "premise: the line has a height");
        assert!(t.modal_key(0, 0x1b, 0, 1));
        t.inspect();
        assert_eq!(height(&mut t), ended, "and it is part of what is frozen after that");
    }

    #[test]
    fn the_caret_drags_the_view_and_the_frame_maps_every_block() {
        // H-4d: the reader's caret is visible after every render (Helix: the
        // view follows the cursor), and the block frame covers the whole
        // history in transcript order (the click hit map).
        for pin in [false, true] {
            let mut gs = GlyphSource::new_vendored(512);
            let sheet = crate::layout::daylight_sheet(100);
            let (cw, ch, _) = gs.mono_cell();
            let mut t = history_tile(20, 4, 1000);
            push_history(&mut t, 40, 3, 'm');
            let ids: Vec<u64> = t.scrollback.frozen_blocks().iter().map(|b| b.id).collect();
            t.apply(Record::CellDiff {
                changed: vec![(0, 0, cell('s'))],
                cursor: (0, 1, true),
                wrapped: vec![],
                top_continues: false,
            });
            if pin {
                t.apply(Record::Control(Control::ScreenErased));
            }
            // A 12-row view over a 4-row grid.
            let (w, h) = ((20 * cw) as usize, (12 * ch) as usize);
            let viewh = h as i32;

            // At the bottom: every block is in the frame, in order, y
            // ascending without overlap; the oldest is above the view.
            let mut su = 0;
            t.render(&mut Cartoon::new(), w, h, &mut gs, &sheet, &mut su);
            assert_eq!(su, 0);
            // ... then the open block, then the live grid (the virtual trailing block).
            let want: Vec<u64> = ids.iter().copied().chain([u64::MAX, GRID_KEY]).collect();
            assert_eq!(t.frame.iter().map(|f| f.0).collect::<Vec<_>>(), want);
            assert!(
                t.frame.windows(2).all(|p| p[0].1 + p[0].2 <= p[1].1),
                "frame y ascends without overlap"
            );
            assert!(
                t.frame[0].1 + t.frame[0].2 <= 0,
                "the oldest block is above the view"
            );
            let newest = t.frame[ids.len() - 1];
            assert_eq!(newest.1 + newest.2 > 0, !pin, "the newest is in view unless a clear pinned the tail");
            assert_eq!(t.hit(newest.1), Some((newest.0, newest.1)));
            assert_eq!(t.hit(newest.1 + newest.2 - 1), Some((newest.0, newest.1)));
            assert_eq!(
                t.hit(t.frame[0].1 - 1),
                None,
                "the leading gap hits nothing"
            );

            // Where the block the caret is painted as lies.
            let normal = mode_fill(crate::modeview::DisplayMode::Normal, &sheet);
            let mut caret = |t: &mut Tile, su: &mut i32| {
                let mut cart = Cartoon::new();
                t.render(&mut cart, w, h, &mut gs, &sheet, su);
                let f = filled(&cart, normal);
                assert_eq!(f.len(), 1, "one caret: {f:?}");
                assert!(f[0].1 >= 0 && f[0].1 + f[0].3 <= viewh, "in view: {f:?} of {viewh}");
                (f[0].1, f[0].1 + f[0].3)
            };
            t.inspect();
            assert!(caret(&mut t, &mut su).0 >= view(&t).frame.last().unwrap().1, "on the live grid's copy");
            assert_eq!(su, 0);
            let mut keys = GlyphSource::new_vendored(512);
            press(&mut t, "gg", &sheet, &mut keys);
            let (y, _) = caret(&mut t, &mut su);
            assert!(su > 0, "the view scrolled up: {su}");
            let oldest = view(&t).frame[0];
            assert!((oldest.1..oldest.1 + oldest.2).contains(&y), "in the oldest block");
            assert_eq!(y, 0, "its first line at the top");
            // A line at a time down: the view holds still while the caret can move in it.
            let top = su;
            press(&mut t, "j", &sheet, &mut keys);
            assert!(caret(&mut t, &mut su).0 > y);
            assert_eq!(su, top);
            press(&mut t, "G", &sheet, &mut keys);
            assert_eq!(caret(&mut t, &mut su).1, viewh, "down no further than the last line needs");
            // The wheel takes the view as far as there is text, and the caret along.
            su = i32::MAX;
            t.view_moved();
            caret(&mut t, &mut su);
            assert!((top..i32::MAX).contains(&su), "clamped, and not brought back: {su}");
        }
    }

    #[test]
    fn forgetting_the_history_ends_the_inspection_of_it() {
        let (mut t, ..) = seam_tile(12, 4, b"a\r\nb\r\nc\r\nd\r\ne\r\n$");
        t.inspect();
        t.forget_history();
        assert!(t.insp().is_none());
        assert!(!t.modal_key(0, 'j' as u32, 0, 1), "the keys are the program's again");
    }

    #[test]
    fn what_an_inspection_holds_makes_room_in_the_tiles_budget() {
        let (mut t, mut p, mut v) = seam_tile(40, 4, b"");
        for i in 0..40 {
            let zone = alloc::format!("\x1b]1936;v1;zone;k=output\x1b\\output {i}\r\n\x1b]1936;v1;/zone\x1b\\");
            seam_step(&mut t, &mut p, &mut v, zone.as_bytes());
        }
        let stored = t.scrollback.stored_cost();
        t.scrollback.set_max_cost(stored);
        let blocks = t.scrollback.frozen_blocks().len();
        assert!(blocks > 30, "premise: it all fits");
        t.inspect();
        assert!(t.scrollback.frozen_blocks().len() < blocks, "the oldest went for the copies");
        assert_eq!(view(&t).scrollback.blocks_dropped(), t.scrollback.blocks_dropped(), "and from the view with them");
        let held = t.insp().unwrap().cost(&view(&t).scrollback);
        assert!(t.scrollback.stored_cost() + held <= stored);
        t.leave_inspection();
        for _ in 0..40 {
            seam_step(&mut t, &mut p, &mut v, b"\x1b]1936;v1;zone;k=output\x1b\\one more\r\n\x1b]1936;v1;/zone\x1b\\");
        }
        assert!(t.scrollback.stored_cost() + held > stored, "and theirs is the history's again after");
    }

    #[test]
    fn a_reader_whose_place_expired_is_told_and_left_in_the_view() {
        let sheet = &inst_sheet();
        let mut gs = GlyphSource::new_vendored(512);
        let (mut t, mut p, mut v) = seam_tile(20, 3, b"");
        let mut zones = |t: &mut Tile, from: usize, n: usize| {
            for i in from..from + n {
                let zone = alloc::format!("\x1b]1936;v1;zone;k=output\x1b\\output {i}\r\n\x1b]1936;v1;/zone\x1b\\");
                seam_step(t, &mut p, &mut v, zone.as_bytes());
            }
        };
        zones(&mut t, 0, 12);
        t.scrollback.set_max_cost(t.scrollback.stored_cost() * 2);
        let mut su = 0;
        press(&mut t, "\x1bggvj", sheet, &mut gs);
        t.render(&mut Cartoon::new(), 400, 100, &mut gs, sheet, &mut su);
        assert_eq!(t.insp_mut().unwrap().take_note(), None);
        assert_eq!(t.insp().unwrap().yank(&view(&t).scrollback).lines().next(), Some("output 0"));
        zones(&mut t, 12, 60);
        assert!(t.scrollback.blocks_dropped() > 2, "premise: the budget dropped the oldest");
        t.render(&mut Cartoon::new(), 400, 100, &mut gs, sheet, &mut su);
        let i = t.insp_mut().expect("still inspecting");
        assert_eq!(i.take_note(), Some(crate::inspect::Note::Expired));
        assert_eq!(i.selection(), None);
        assert_eq!(i.take_note(), None, "said once");
        // What is left still moves, and still ends where it did.
        press(&mut t, "G0", sheet, &mut gs);
        let last = t.insp().unwrap().yank(&view(&t).scrollback);
        press(&mut t, "gg", sheet, &mut gs);
        let first = t.insp().unwrap().yank(&view(&t).scrollback);
        assert!(last.is_empty() && first.starts_with("output"), "{first:?} .. {last:?}");
    }

    /// Objects in a table with a right-hand column, in the history and on the
    /// live grid, under a sheet that reserves its lane.
    #[test]
    fn an_object_is_where_the_last_frame_put_it() {
        for sheet in sheets().iter() {
            let mut gs = GlyphSource::new_vendored(512);
            let (cw, ch, _) = gs.mono_cell();
            let (w, h) = ((40 * cw) as usize, (20 * ch) as usize);
            let (mut t, mut p, mut v) = seam_tile(40, 5, b"");
            let listing = |n: usize| {
                let mut b = b"\x1b]1936;v1;zone;k=output\x1b\\\x1b]1936;v1;table;cols=lr\x1b\\".to_vec();
                for i in 0..n {
                    let row = alloc::format!(
                        "\x1b]1936;v1;row\x1b\\\x1b]1936;v1;cell\x1b\\name {i}\x1b]1936;v1;/cell\x1b\\   \x1b]1936;v1;cell\x1b\\\x1b]1936;v1;obj;type=path;ref=/f/{i}\x1b\\file{i}\x1b]1936;v1;/obj\x1b\\\x1b]1936;v1;/cell\x1b\\\x1b]1936;v1;/row\x1b\\\r\n"
                    );
                    b.extend_from_slice(row.as_bytes());
                }
                b.extend_from_slice(b"\x1b]1936;v1;/table\x1b\\\x1b]1936;v1;/zone\x1b\\");
                b
            };
            seam_step(&mut t, &mut p, &mut v, &listing(20));
            // The second is not over, and has begun to scroll into the history.
            let mut b = listing(8);
            b.truncate(b.len() - b"\x1b]1936;v1;/table\x1b\\\x1b]1936;v1;/zone\x1b\\".len());
            seam_step(&mut t, &mut p, &mut v, &b);
            let mut su = 0;
            t.render(&mut Cartoon::new(), w, h, &mut gs, sheet, &mut su);
            assert_eq!(t.lane, crate::indicator::lane(sheet) > 0, "premise: the lane is taken where there is one");
            let centre = |r: (i32, i32, i32, i32)| (r.0 + r.2 / 2, r.1 + r.3 / 2);
            // Every object in view answers a click, live and inspected alike.
            let hits = |t: &mut Tile, gs: &mut GlyphSource| {
                let mut out: Vec<Placed> = Vec::new();
                for y in (0..h as i32).step_by(9) {
                    for x in (0..w as i32).step_by(9) {
                        if let Some(o) = t.object_at(x, y, sheet, gs) {
                            if !out.contains(&o) {
                                out.push(o);
                            }
                        }
                    }
                }
                out
            };
            let live = hits(&mut t, &mut gs);
            assert!(live.len() > 4, "{live:?}");
            assert!(live.iter().any(|o| t.hit(centre(o.0).1).unwrap().0 == GRID_KEY), "some on the grid");
            assert!(live.iter().any(|o| t.hit(centre(o.0).1).unwrap().0 == u64::MAX), "some in the open block");
            press(&mut t, "\x1b", sheet, &mut gs);
            // The live screen goes on to something else, with a new open block.
            seam_step(&mut t, &mut p, &mut v, b"\x1b]1936;v1;/table\x1b\\\x1b]1936;v1;/zone\x1b\\");
            seam_step(&mut t, &mut p, &mut v, &b);
            t.render(&mut Cartoon::new(), w, h, &mut gs, sheet, &mut su);
            assert_eq!(hits(&mut t, &mut gs), live);
            // And each is where the caret stepping to it paints its mark.
            for back in 1..=28 {
                assert_eq!(press(&mut t, "[o", sheet, &mut gs), Act::Move(crate::inspect::Motion::PrevObject, 1));
                let mut cart = Cartoon::new();
                t.render(&mut cart, w, h, &mut gs, sheet, &mut su);
                let (r, ty, refv) = t.object_at_caret(sheet, &mut gs).expect("on one");
                let n = if back <= 8 { 8 - back } else { 28 - back };
                assert_eq!((&*ty, &*refv), ("path", &*alloc::format!("/f/{n}")), "{back}");
                let mark = (r.0, r.1 + r.3 - sheet.mark_w, r.2, sheet.mark_w);
                assert_eq!(filled(&cart, sheet.accent).iter().filter(|f| **f == mark).count(), 1, "{mark:?} {back}");
                let (x, y) = centre(r);
                assert_eq!(t.object_at(x, y, sheet, &mut gs), Some((r, ty, alloc::format!("/f/{n}").into())));
            }
            // From elsewhere on its row Enter means the row's first, unmarked.
            press(&mut t, "0", sheet, &mut gs);
            let mut cart = Cartoon::new();
            t.render(&mut cart, w, h, &mut gs, sheet, &mut su);
            let (r, _, refv) = t.object_at_caret(sheet, &mut gs).expect("the row's");
            assert_eq!(&*refv, "/f/0");
            let mark = (r.0, r.1 + r.3 - sheet.mark_w, r.2, sheet.mark_w);
            assert!(!filled(&cart, sheet.accent).contains(&mark));
        }
    }

    /// A tile on a surface, the pointer over it and the time.
    struct Desk<'a> {
        t: Tile,
        p: kaua_term::Producer,
        v: vt::Vt,
        gs: GlyphSource,
        sheet: &'a Sheet,
        size: (usize, usize),
        up: i32,
        now: u64,
    }

    const MS: u64 = 1_000_000;

    impl<'a> Desk<'a> {
        fn new(sheet: &'a Sheet, cols: usize, rows: usize, size: (usize, usize), bytes: &[u8]) -> Desk<'a> {
            let (t, p, v) = seam_tile(cols, rows, bytes);
            let mut d = Desk { t, p, v, gs: GlyphSource::new_vendored(512), sheet, size, up: 0, now: 1_000 * MS };
            d.draw();
            d
        }

        fn draw(&mut self) -> (u64, Vec<u32>) {
            let mut c = Cartoon::new();
            self.t.render(&mut c, self.size.0, self.size.1, &mut self.gs, self.sheet, &mut self.up);
            said(&c)
        }

        /// The program prints, and that is shown.
        fn print(&mut self, bytes: &[u8]) {
            seam_step(&mut self.t, &mut self.p, &mut self.v, bytes);
            self.draw();
        }

        fn keys(&mut self, keys: &str) {
            press(&mut self.t, keys, self.sheet, &mut self.gs);
            self.draw();
        }

        /// The middle of the last `ch` of the text, as the last frame has it.
        fn spot(&mut self, ch: char) -> (i32, i32) {
            let (t, sheet, gs) = (&self.t, self.sheet, &mut self.gs);
            let now = t.reader.is_none().then(|| t.freeze(0).unwrap());
            let Reader { i, still, .. } = &**now.as_ref().or(t.reader.as_ref()).unwrap();
            let sb = &still.scrollback;
            let at = (0..i.row_count()).rev().find_map(|r| {
                let col = i.text(sb, (r, 0), (r, 999)).chars().position(|c| c == ch)?;
                Some((r, col))
            });
            let (row, col) = at.unwrap_or_else(|| panic!("no {ch:?} there"));
            let (part, item, sub) = i.place(sb, row).unwrap();
            let want = Want { part, block: i.block(sb, part).unwrap(), view: View::ALL, row: None };
            let laid = still.lay_want(want, still.painted.width, sheet, gs);
            let (x, y, w, h) = crate::extent::bounds(&laid, (item, sub), (col, col + 1), sheet, gs).unwrap();
            let key = i.key_of(sb, part).unwrap();
            let top = still.frame.iter().find(|f| f.0 == key).unwrap().1;
            (x + w / 2, top + y + h / 2)
        }

        /// The pointer moves, and the pass takes a drag there.
        fn go(&mut self, at: (i32, i32)) -> bool {
            self.t.pointer(at);
            self.wait(0)
        }

        fn wait(&mut self, ms: u64) -> bool {
            self.now += ms * MS;
            let went = self.t.drag(self.now, self.size.1 as i32, &mut self.up, self.sheet, &mut self.gs);
            self.draw();
            went
        }

        fn down(&mut self) {
            self.t.press(self.now, self.size.1 as i32, &mut self.up, self.sheet, &mut self.gs);
            self.draw();
        }

        fn up(&mut self) -> Release {
            let r = self.t.release(self.now, self.size.1 as i32, &mut self.up, self.sheet, &mut self.gs);
            self.draw();
            r
        }

        /// A click there, a second after whatever came before it.
        fn click(&mut self, at: (i32, i32)) -> Release {
            self.now += 1_000 * MS;
            self.t.pointer(at);
            self.down();
            self.up()
        }

        fn drag(&mut self, from: char, to: char) {
            self.now += 1_000 * MS;
            let (a, b) = (self.spot(from), self.spot(to));
            self.t.pointer(a);
            self.down();
            self.go(b);
            assert_eq!(self.up(), Release::Selected);
        }

        fn picked(&self) -> Option<String> {
            let i = self.t.insp()?;
            i.selection().map(|(a, b)| i.text(&view(&self.t).scrollback, a, b))
        }

        fn caret(&self) -> (usize, usize) {
            self.t.insp().unwrap().caret()
        }

        fn note(&mut self) -> Option<Note> {
            self.t.insp_mut().unwrap().take_note()
        }
    }

    #[test]
    fn a_mouse_selects_what_it_is_dragged_over() {
        for sheet in sheets().iter() {
            let mut d = Desk::new(sheet, 20, 6, (400, 300), b"abc def\r\nghi jkl\r\nmno pqr\r\n");
            let was = d.draw();
            let (b, k) = (d.spot('b'), d.spot('k'));
            d.t.pointer(b);
            d.down();
            assert!(d.t.insp().is_none() && d.draw() == was, "a press alone does nothing");
            let slop = sheet.ipx(4);
            assert!(!d.go((b.0 + slop, b.1 - slop)) && d.t.insp().is_none(), "nor does a pointer that shakes");
            assert!(d.go(k));
            assert_eq!(d.picked().unwrap(), "bc def\nghi jk");
            assert_eq!(d.t.insp().unwrap().mode(), crate::modeview::DisplayMode::Visual);
            assert!(!d.wait(5), "with no motion there is nothing to do");
            let e = d.spot('e');
            assert!(d.go(e));
            assert_eq!(d.picked().unwrap(), "bc de", "the drag goes back");
            assert_eq!(d.up(), Release::Selected);
            assert_eq!(d.picked().unwrap(), "bc de", "the button ends the drag, not the selection");
            assert!(!d.go(k), "and the pointer goes on alone");
            d.drag('q', 'h');
            assert_eq!(d.picked().unwrap(), "hi jkl\nmno pq", "from the end to the start");
            assert_eq!(d.caret(), (1, 1), "the caret is at the end that moves");
            let n = d.spot('n');
            d.t.pointer((n.0, n.1));
            d.now += 1_000 * MS;
            d.down();
            d.go((n.0 + slop + 1, n.1));
            assert_eq!(d.picked().map(|p| p.starts_with('n')), Some(true), "further than that it is a drag");
            d.t.pointer((390, n.1));
            assert_eq!(d.up(), Release::Selected);
            assert_eq!(d.picked().unwrap(), "no pqr", "the button came up past the line's end");
        }
    }

    #[test]
    fn a_drag_begins_in_what_was_shown_at_the_press() {
        for sheet in sheets().iter() {
            let mut d = Desk::new(sheet, 20, 4, (400, 300), b"abc\r\ndef\r\nghi\r\n");
            let (e, h) = (d.spot('e'), d.spot('h'));
            d.t.pointer(e);
            d.down();
            d.print(b"one\r\ntwo\r\nthree\r\nfour\r\nfive\r\nsix\r\nseven\r\neight\r\nnine\r\nten\r\n");
            assert!(d.t.insp().is_none(), "output goes on under a button held");
            d.go(h);
            assert_eq!(d.picked().unwrap(), "ef\ngh");
            assert_eq!((d.spot('e'), d.spot('h')), (e, h), "and it is back where it was pressed on");
            let i = d.t.insp().unwrap();
            let (rows, cost) = (i.row_count(), i.cost(&view(&d.t).scrollback));
            assert_eq!(i.text(&view(&d.t).scrollback, (0, 0), (rows, 0)).trim_end(), "abc\ndef\nghi");
            assert!(cost > 0);
            d.up();
            d.t.leave_inspection();
            d.draw();
            d.spot('v');
            // A click leaves no trace of the view it did not need.
            let was = d.draw();
            let n = d.spot('n');
            assert_eq!(d.click(n), Release::Click(None));
            assert!(d.t.insp().is_none() && d.draw() == was);
        }
    }

    /// The same in a view that was scrolled up, whatever moved it since: output moves the
    /// history under it, and a key for the program takes it to the end.
    #[test]
    fn a_drag_begins_where_a_view_of_the_history_was() {
        for sheet in sheets().iter() {
            let went = |output: bool, typed: bool| {
                let text: String = (0..60).map(|i| alloc::format!("line {i} abcdefgh\r\n")).collect();
                let mut d = Desk::new(sheet, 30, 6, (400, 300), text.as_bytes());
                d.up = 333;
                d.draw();
                let was = (d.up, d.draw());
                d.t.pointer((90, 100));
                d.down();
                if output {
                    d.print((60..90).map(|i| alloc::format!("line {i} abcdefgh\r\n")).collect::<String>().as_bytes());
                    assert!(d.up > was.0, "premise: the live view goes on with its place");
                }
                if typed {
                    d.up = 0;
                    d.draw();
                }
                assert!(!output && !typed || d.draw() != was.1 || d.up != was.0, "premise");
                let mut at = Vec::new();
                for to in [(130, 160), (131, 161), (60, 30)] {
                    d.go(to);
                    at.push((d.up, d.picked().expect("a selection")));
                }
                assert_eq!(at[0].0, was.0, "{output} {typed}: it shows what was pressed on");
                assert!(at[0].1.lines().count() > 1, "premise: {:?}", at[0].1);
                at
            };
            let still = went(false, false);
            for (output, typed) in [(true, false), (false, true), (true, true)] {
                assert_eq!(went(output, typed), still, "{output} {typed}");
            }
        }
    }

    /// One frame makes a long zone a document. Under a reader, or a button that is down, that
    /// copies the marks of its parts and none of the text, and the view keeps what they had.
    #[test]
    fn a_frame_under_a_view_copies_no_history() {
        let sheet = &inst_sheet();
        let z = |s: &str| alloc::format!("\x1b]1936;v1;{s}\x1b\\");
        for button in [false, true] {
            let text = z("zone;k=output") + &"a line of some length\r\n".repeat(20_000);
            let mut d = Desk::new(sheet, 40, 6, (400, 300), text.as_bytes());
            if button {
                d.t.pointer((60, 100));
                d.down();
            } else {
                d.t.inspect();
            }
            let all = |t: &Transcript, c: crate::transcript::LineClass| t.frozen_blocks().iter().all(|b| b.class() == c);
            let (parts, text) = (d.t.scrollback.frozen_blocks().len(), d.t.scrollback.stored_cost());
            assert!(parts > 60 && text > 1 << 20, "premise: {parts} parts of {text}");
            let mut out = Vec::new();
            d.p.feed(&mut d.v, z("em;class=strong").as_bytes(), &mut out);
            let ((), most, _) = crate::short::peak(|| out.into_iter().for_each(|r| d.t.apply(r)));
            let marks = d.t.scrollback.marks_bytes();
            assert!(most as usize <= marks + (64 << 10) && marks < text / 8, "button {button}: {most} bytes, {marks} of marks");
            assert_eq!(d.t.scrollback.blocks_dropped(), 0, "nor does it cost any");
            assert!(all(&d.t.scrollback, crate::transcript::LineClass::Doc), "premise: they are a document");
            assert!(all(&d.t.view_mut().unwrap().still.scrollback, crate::transcript::LineClass::Raw), "and were none");
        }
    }

    /// What of the history a view comes to hold alone is reckoned as that happens, whatever is
    /// said, and is what it holds. Nothing is, once it has gone.
    #[test]
    fn what_a_view_is_left_alone_with_is_reckoned_as_it_happens() {
        let sheet = &inst_sheet();
        let [mut copied, mut dropped] = [0; 2];
        for seed in 1..=40u32 {
            let mut rng = seed.wrapping_mul(0x9E37_79B9) | 1;
            let mut next = |k: u32| {
                rng ^= rng << 13;
                rng ^= rng >> 17;
                rng ^= rng << 5;
                (rng >> 7) % k
            };
            let mut d = Desk::new(sheet, 40, 8, (300, 200), random_output(&mut next, 1, 20).as_bytes());
            if seed % 4 < 2 {
                d.t.set_content_budget(2 * d.t.scrollback.stored_cost() + (32 << 10));
            }
            if seed % 2 == 0 {
                assert!(d.t.inspect());
            } else {
                d.t.pointer((60, 100));
                d.down();
            }
            for _ in 0..30 {
                let mut out = Vec::new();
                d.p.feed(&mut d.v, random_output(&mut next, 1, 2).as_bytes(), &mut out);
                for rec in out {
                    d.t.apply(rec);
                    let theirs = d.t.scrollback.theirs();
                    let Some(r) = d.t.view_mut() else { panic!("premise: a view, seed {seed}") };
                    assert_eq!(theirs, r.still.scrollback.left_alone_with(), "seed {seed}");
                    copied += (theirs > 0) as i32;
                }
            }
            dropped += d.t.scrollback.blocks_dropped() as i32;
            d.t.let_go();
            d.t.leave_inspection();
            assert_eq!(d.t.scrollback.theirs(), 0);
        }
        assert!(copied > 100 && dropped > 100, "premise: {copied} {dropped}");
    }

    /// A view that nobody has seen lets go of what the budget drops, and of a picture that has
    /// come it lays the block with the caption anew, not one that names it in other text.
    #[test]
    fn a_view_under_a_button_goes_on_with_the_history() {
        let sheet = &inst_sheet();
        let mut d = Desk::new(sheet, 40, 4, (400, 300), b"");
        let picture = alloc::format!("\x1b]1936;v1;obj;type=inline-image;ref={:032x}\x1b\\caption\x1b]1936;v1;/obj\x1b\\", 1);
        for i in 0..40 {
            let said = match i {
                33 => picture.clone(),
                34 => alloc::format!("see {picture} there"),
                _ => alloc::format!("output {i}"),
            };
            d.print(alloc::format!("\x1b]1936;v1;zone;k=output\x1b\\{said}\r\n\x1b]1936;v1;/zone\x1b\\").as_bytes());
        }
        d.t.scrollback.set_max_cost(d.t.scrollback.stored_cost());
        d.t.pointer((60, 280));
        d.down();
        for i in 0..20 {
            d.print(alloc::format!("\x1b]1936;v1;zone;k=output\x1b\\more {i}\r\n\x1b]1936;v1;/zone\x1b\\").as_bytes());
        }
        let dropped = d.t.scrollback.blocks_dropped();
        let its = &d.t.mouse.unseen().expect("premise").still;
        assert!(dropped > 10 && its.scrollback.blocks_dropped() == dropped, "{dropped}");
        let marked = |t: &Tile| {
            let its = &t.mouse.unseen().unwrap().still;
            let text = |b: &Block| -> String {
                let lines = b.items.iter().filter_map(|i| if let Item::Line(l) = i { Some(l) } else { None });
                lines.flat_map(|l| l.cells.iter().map(|c| c.ch)).collect()
            };
            let of = its.heights.iter().filter(|at| at.stale).map(|at| text(its.scrollback.block_by_id(at.id).unwrap()));
            (its.heights.len(), of.collect::<Vec<_>>())
        };
        let (all, none) = marked(&d.t);
        assert!(all > 10 && none.is_empty(), "premise: {all} blocks, marked {none:?}");
        assert!(d.t.place_image(1, 8, 8, vec![0xFF33_6699; 64]));
        assert_eq!(marked(&d.t), (all, alloc::vec![String::from("caption")]));
    }

    /// What a reader holds is there already when the history is told to stop growing.
    #[test]
    fn a_history_that_stops_growing_under_a_reader_drops_nothing_for_that() {
        let sheet = &inst_sheet();
        let mut d = Desk::new(sheet, 40, 4, (400, 300), "a line\r\n".repeat(30_000).as_bytes());
        d.t.inspect();
        let blocks = d.t.scrollback.frozen_blocks().len();
        assert!(blocks > 60 && d.t.scrollback.stored_cost() > STILL_MIN_COST, "premise: {blocks}");
        d.t.stop_growing(true);
        assert_eq!((d.t.scrollback.frozen_blocks().len(), d.t.scrollback.blocks_dropped()), (blocks, 0));
    }

    /// Nor does a reader who begins when it has stopped, on a long history and on one that has just
    /// begun; and it does not grow for that when they leave.
    #[test]
    fn a_reader_of_a_history_that_stands_still_costs_it_nothing() {
        let sheet = &inst_sheet();
        for (lines, least) in [(30_000, false), (300, true)] {
            let mut d = Desk::new(sheet, 40, 4, (400, 300), "a line\r\n".repeat(lines).as_bytes());
            let had = |d: &Desk| (d.t.scrollback.stored_cost(), d.t.scrollback.frozen_blocks().len(), d.t.scrollback.blocks_dropped());
            let was = had(&d);
            assert!((was.0 < STILL_MIN_COST) == least && (least || was.1 > 60), "premise: {was:?}");
            d.t.stop_growing(true);
            let most = d.t.scrollback.max_cost();
            for _ in 0..3 {
                assert!(d.t.inspect());
                assert_eq!((had(&d), d.t.reader.as_ref().unwrap().still.scrollback.blocks_dropped()), (was, 0));
                assert!(d.t.scrollback.counted() > was.0, "premise: they hold something");
                d.t.leave_inspection();
                assert_eq!((had(&d), d.t.scrollback.max_cost()), (was, most));
            }
            // What comes pushes out the oldest, under a reader too.
            for reads in [true, false] {
                if reads {
                    assert!(d.t.inspect());
                }
                d.print("a line\r\n".repeat(20_000).as_bytes());
                d.t.leave_inspection();
                assert!(d.t.scrollback.stored_cost() <= most + most / 8 + 8192, "{} of {most}", d.t.scrollback.stored_cost());
            }
            assert!(d.t.scrollback.blocks_dropped() > was.2);
        }
    }

    /// The screen of a full-screen program is that alone: no badge of a command that failed
    /// before it stands under it.
    #[test]
    fn a_programs_screen_has_no_badge_of_the_shells() {
        let sheet = &inst_sheet();
        let z = |s: &str| alloc::format!("\x1b]1936;v1;{s}\x1b\\");
        let failed = z("zone;k=output") + "no\r\n" + &z("mark;k=exit;code=1") + &z("/zone");
        let mut d = Desk::new(sheet, 20, 6, (400, 300), (failed.clone() + &failed + "\x1b[?1049h\x1b[Happ").as_bytes());
        let (cols, rows) = d.t.grid.dims();
        let all = d.t.scrollback.live_block(d.t.grid.cells(), cols, rows, &vec![false; rows], &SpanMap::new(), false).0;
        assert_eq!(all.badges.len(), 2, "premise: rows of no zone have the badges of all");
        d.t.inspect();
        let tail = d.t.insp().unwrap().tail();
        assert!(tail.badges.is_empty() && tail.first_zone.is_none(), "{:?}", tail.badges);
    }

    #[test]
    fn a_drag_s_view_makes_room_in_the_tiles_budget() {
        let sheet = &inst_sheet();
        let mut d = Desk::new(sheet, 40, 4, (400, 300), b"");
        for i in 0..40 {
            d.print(alloc::format!("\x1b]1936;v1;zone;k=output\x1b\\output {i}\r\n\x1b]1936;v1;/zone\x1b\\").as_bytes());
        }
        d.print(b"abc");
        let stored = d.t.scrollback.stored_cost();
        d.t.scrollback.set_max_cost(stored);
        let blocks = d.t.scrollback.frozen_blocks().len();
        let (a, c) = (d.spot('a'), d.spot('c'));
        d.click(a);
        d.now += 1_000 * MS;
        d.down();
        assert_eq!(d.t.scrollback.frozen_blocks().len(), blocks, "a press costs no history");
        d.go((c.0 + 20, c.1));
        assert!(d.t.scrollback.frozen_blocks().len() < blocks, "what is inspected does");
        assert_eq!(d.picked().unwrap(), "abc");
    }

    /// A row that lands late in a block makes the view under a button hold that block alone.
    /// It is the history's to pay for when the view is shown.
    #[test]
    fn a_late_row_under_a_button_costs_no_history() {
        let sheet = &inst_sheet();
        let mut d = Desk::new(sheet, 40, 4, (400, 300), b"");
        let zone = |said: &str| alloc::format!("\x1b]1936;v1;zone;k=output\x1b\\{said}\x1b]1936;v1;/zone\x1b\\");
        for i in 0..40 {
            d.print(zone(&alloc::format!("output {i}\r\n")).as_bytes());
        }
        d.print(zone(&(0..200).map(|i| alloc::format!("a long one {i}\r\n")).collect::<String>()).as_bytes());
        let room = 4096;
        d.t.scrollback.set_max_cost(d.t.scrollback.stored_cost() + room);
        d.t.pointer((60, 200));
        d.down();
        d.print(b"x\r\ny\r\n");
        assert!(d.t.scrollback.theirs() > 2 * room, "premise: {}", d.t.scrollback.theirs());
        assert_eq!(d.t.scrollback.blocks_dropped(), 0);
        d.go((160, 200));
        assert!(d.t.insp().is_some() && d.t.scrollback.blocks_dropped() > 0, "what is inspected does");
    }

    #[test]
    fn a_click_places_the_readers_caret_and_only_the_readers() {
        for sheet in sheets().iter() {
            let mut d = Desk::new(sheet, 20, 6, (400, 300), b"abc def\r\nghi jkl\r\nmno");
            let was = d.draw();
            let k = d.spot('k');
            assert_eq!(d.click(k), Release::Click(None));
            assert!(d.t.insp().is_none() && d.draw() == was, "the keys stay the program's");
            d.keys("\x1b");
            d.click(k);
            assert_eq!((d.caret(), d.picked()), ((1, 5), None));
            d.drag('a', 'e');
            let h = d.spot('h');
            d.t.pointer(h);
            d.now += 1_000 * MS;
            d.down();
            assert!(d.picked().is_some(), "not before the button is up");
            assert_eq!(d.up(), Release::Click(None));
            assert_eq!((d.caret(), d.picked()), ((1, 1), None));
            d.click((399, h.1));
            assert_eq!(d.caret(), (1, 7), "past the text: the line's end");
            d.click((h.0, 299));
            assert_eq!(d.caret().0, 2, "under it: its last line");
            d.click((0, 0));
            assert_eq!(d.caret(), (0, 0));
            // A line up is up from where the mouse has put the caret.
            let (k, b) = (d.spot('k'), d.spot('b'));
            d.click(k);
            d.keys("k");
            assert_eq!(d.caret(), (0, 5));
            d.click(h);
            d.keys("k");
            assert_eq!(d.caret(), (0, 1));
            d.click(k);
            d.keys("k");
            d.drag('a', 'h');
            d.keys("k");
            assert_eq!(d.caret(), (0, 1));
            d.keys("\x1b");
            assert_eq!(d.spot('b'), b);
        }
    }

    #[test]
    fn a_second_press_selects_a_word_and_a_third_a_line() {
        for sheet in sheets().iter() {
            for inspected in [false, true] {
                let mut d = Desk::new(sheet, 30, 6, (500, 300), b"ab  cde.fgh/ij\r\nklm nop qrs\r\n\r\ntu v");
                if inspected {
                    d.keys("\x1b");
                }
                let (e, dot) = (d.spot('d'), d.spot('.'));
                d.click(e);
                assert_eq!(d.picked(), None);
                d.now += 500 * MS;
                d.down();
                assert_eq!(d.picked().unwrap(), "cde", "at once, not when the button comes up");
                assert_eq!(d.caret(), (0, 6));
                assert_eq!(d.up(), Release::Selected);
                d.now += 500 * MS;
                d.down();
                assert_eq!(d.picked().unwrap(), "ab  cde.fgh/ij");
                assert_eq!(d.caret(), (0, 13), "on the line's last character");
                d.up();
                d.down();
                assert!(d.picked().is_some());
                assert_eq!(d.up(), Release::Click(None), "the fourth is a first again");
                assert_eq!(d.picked(), None);
                // Too late, and too far away.
                d.click(e);
                d.now += 501 * MS;
                d.down();
                assert_eq!(d.up(), Release::Click(None));
                let slop = sheet.ipx(4);
                d.click(e);
                d.t.pointer((e.0 - slop - 1, e.1));
                d.down();
                assert_eq!(d.up(), Release::Click(None));
                d.click(e);
                d.t.pointer((e.0 - slop, e.1 + slop));
                d.down();
                assert_eq!(d.up(), Release::Selected);
                assert_eq!(d.picked().unwrap(), "cde");
                // A run of signs, a run of blanks.
                d.click(dot);
                d.down();
                d.up();
                assert_eq!(d.picked().unwrap(), ".");
            }
        }
    }

    #[test]
    fn a_drag_after_a_second_press_goes_word_by_word() {
        for sheet in sheets().iter() {
            let mut d = Desk::new(sheet, 30, 6, (500, 300), b"abc def ghi\r\njkl mno pqr\r\n\r\nstu");
            let (e, n, b, k) = (d.spot('e'), d.spot('n'), d.spot('b'), d.spot('k'));
            d.click(e);
            d.down();
            d.go(n);
            assert_eq!((d.picked().unwrap().as_str(), d.caret()), ("def ghi\njkl mno", (1, 6)));
            d.go(b);
            assert_eq!((d.picked().unwrap().as_str(), d.caret()), ("abc def", (0, 0)), "the word begun on stays whole");
            d.up();
            d.click(k);
            d.down();
            d.up();
            d.down();
            d.go(e);
            assert_eq!((d.picked().unwrap().as_str(), d.caret()), ("abc def ghi\njkl mno pqr", (0, 0)));
            let s = d.spot('t');
            d.go(s);
            assert_eq!((d.picked().unwrap().as_str(), d.caret()), ("jkl mno pqr\n\nstu", (3, 2)));
            d.up();
        }
    }

    #[test]
    fn a_click_on_an_object_is_answered_when_the_button_is_up() {
        for sheet in sheets().iter() {
            let link = |n: &str| alloc::format!("\x1b]1936;v1;obj;type=path;ref=/f/{n}\x1b\\{n}\x1b]1936;v1;/obj\x1b\\");
            let text = alloc::format!("see {} or {}\r\n", link("xyz"), link("uvw"));
            let mut d = Desk::new(sheet, 30, 4, (500, 300), text.as_bytes());
            let (y, v) = (d.spot('y'), d.spot('v'));
            let on = |r: Release| match r {
                Release::Click(Some((_, ty, refv))) => alloc::format!("{ty} {refv}"),
                r => alloc::format!("{r:?}"),
            };
            let there = d.t.object_at(y.0, y.1, sheet, &mut d.gs);
            assert_eq!(d.click(y), Release::Click(there));
            assert!(d.t.insp().is_none(), "the keys stay the program's");
            // Its menu came between: a press after that is a first one.
            d.t.opened_a_menu();
            d.down();
            assert_eq!(on(d.up()), "path /f/xyz");
            // Where none came, as while a command runs, it is a second one.
            d.down();
            assert_eq!((d.up(), d.picked().as_deref()), (Release::Selected, Some("xyz")));
            d.t.leave_inspection();
            d.draw();
            // What was pressed on, not what has come there since.
            d.now += 1_000 * MS;
            d.down();
            d.print(b"1\r\n2\r\n3\r\n4\r\n5\r\n6\r\n7\r\n8\r\n9\r\n10\r\n11\r\n12\r\n13\r\n14\r\n15\r\n16\r\n17\r\n18\r\n19\r\n20\r\n");
            assert_eq!(on(d.up()), "path /f/xyz");
            // A drag may begin on one.
            let mut d = Desk::new(sheet, 30, 4, (500, 300), text.as_bytes());
            d.t.pointer(y);
            d.down();
            d.go(v);
            assert_eq!(d.up(), Release::Selected);
            assert_eq!(d.picked().unwrap(), "yz or uv");
            // The reader's caret goes to it.
            assert_eq!(on(d.click(y)), "path /f/xyz");
            assert_eq!((d.caret(), d.picked()), ((0, 5), None));
        }
    }

    #[test]
    fn a_drag_held_at_the_edge_goes_on() {
        for sheet in sheets().iter() {
            let mut text = String::new();
            for i in 0..200 {
                text += &alloc::format!("line {i}\r\n");
            }
            let h = 300;
            let mut d = Desk::new(sheet, 20, 5, (400, h as usize), text.as_bytes());
            d.print(b"ab");
            let (a, last) = (d.spot('a'), 200);
            d.t.pointer(a);
            d.down();
            assert_eq!(d.t.drag_due(), None);
            d.go((a.0, 1));
            assert_eq!(d.t.drag_due(), None, "inside the view a drag waits for the pointer");
            assert!(!d.wait(1_000));
            d.go((a.0, 0));
            let top = d.caret().0;
            assert_eq!(d.t.drag_due(), Some(d.now + 40 * MS));
            assert!(!d.wait(39) && d.caret().0 == top);
            assert!(d.wait(1));
            assert_eq!(d.caret().0, top - 1, "a line at a time");
            let up = d.up;
            assert!(up > 0, "and the view follows");
            for _ in 1..25 {
                assert!(d.wait(40));
            }
            assert_eq!(d.caret().0, top - 25);
            assert!(d.wait(40) && d.up > up);
            assert_eq!(d.caret().0, top - 27, "after a second, two at a time");
            assert_eq!(d.t.insp().unwrap().selection().unwrap().1, (last, 0));
            // Away from the edge it stops, and back there begins anew.
            d.go((a.0, 100));
            assert_eq!(d.t.drag_due(), None);
            d.go((a.0, 0));
            let at = d.caret().0;
            d.wait(40);
            assert_eq!(d.caret().0, at - 1);
            // Motion along the edge does not put it off.
            for x in 1..=4 {
                d.now += 10 * MS;
                d.go((a.0 + x, 0));
            }
            assert_eq!(d.caret().0, at - 2);
            // To the start of the text and no further.
            let mut n = 0;
            while d.t.drag_due().is_some() {
                d.wait(40);
                n += 1;
                assert!(n < 200, "at {:?}", d.caret());
            }
            assert_eq!(d.caret().0, 0);
            // Down again, past the end of the view.
            d.go((a.0, h - 2));
            assert_eq!(d.t.drag_due(), None);
            let low = d.caret().0;
            d.go((a.0, h - 1));
            for i in 1..4 {
                d.wait(40);
                assert_eq!(d.caret().0, low + i);
            }
            d.up();
            assert_eq!(d.t.drag_due(), None, "the button ends it");
            assert!(d.picked().unwrap().ends_with("\nline 199\na"));
        }
    }

    #[test]
    fn a_drag_past_the_edge_keeps_to_the_pointers_column() {
        for sheet in sheets().iter() {
            let mut text = String::new();
            for i in 0..80 {
                text += if i % 2 == 0 { "abcdefgh\r\n" } else { "x\r\n" };
            }
            let mut d = Desk::new(sheet, 20, 5, (400, 300), text.as_bytes());
            let f = d.spot('f');
            d.t.pointer(f);
            d.down();
            d.go((f.0, 0));
            let mut cols = [false; 2];
            for _ in 0..6 {
                d.wait(40);
                let (r, c) = d.caret();
                assert_eq!(c, [5, 1][r % 2], "row {r}");
                cols[r % 2] = true;
            }
            assert_eq!(cols, [true; 2]);
            // Whole lines, each wider than the tile: a line of the text a time.
            let long = alloc::format!("{}\r\n", "word ".repeat(30));
            let mut d = Desk::new(sheet, 200, 5, (300, 200), long.repeat(20).as_bytes());
            d.click((50, 100));
            d.down();
            d.up();
            d.down();
            d.go((50, 0));
            let row = d.caret().0;
            for i in 1..4 {
                d.wait(40);
                assert_eq!(d.caret(), (row - i, 0));
            }
        }
    }

    #[test]
    fn a_second_press_at_the_edge_does_not_scroll() {
        let sheet = &inst_sheet();
        let text = "abc def\r\n".repeat(60);
        let mut d = Desk::new(sheet, 20, 5, (400, 300), text.as_bytes());
        d.click((60, 0));
        d.down();
        assert!(d.picked().is_some(), "premise");
        assert_eq!(d.t.drag_due(), None);
        d.go((61, 0));
        assert!(d.t.drag_due().is_some(), "a drag from there does");
    }

    #[test]
    fn a_drag_whose_start_expired_goes_on_from_the_oldest_row() {
        let sheet = &inst_sheet();
        let mut d = Desk::new(sheet, 40, 4, (400, 300), b"");
        for i in 0..12 {
            d.print(alloc::format!("\x1b]1936;v1;zone;k=output\x1b\\output {i}\r\n\x1b]1936;v1;/zone\x1b\\").as_bytes());
        }
        d.print(b"abc");
        let c = d.spot('c');
        d.t.pointer((0, 0));
        d.down();
        d.go(c);
        let from = d.t.insp().unwrap().selection().unwrap().0;
        d.t.scrollback.set_max_cost(d.t.scrollback.stored_cost() / 2);
        assert!(d.t.scrollback.rows_dropped() as usize > from.0, "premise: its row went");
        d.draw();
        assert_eq!(d.picked(), None, "as with the keys");
        d.go((c.0 - 9, c.1));
        let gone = d.t.scrollback.rows_dropped() as usize;
        assert_eq!(d.t.insp().unwrap().selection().unwrap().0, (gone, 0));
    }

    #[test]
    fn what_a_key_that_copies_or_pastes_may_do() {
        const ACTS: [Act; 4] = [Act::Yank, Act::Paste, Act::ClipCopy, Act::ClipPaste];
        let sheet = &inst_sheet();
        let mut ran = Vec::new();
        beacon::wire::open(&mut ran, beacon::wire::Op::Zone, &[("k", "output")]);
        beacon::wire::point(&mut ran, beacon::wire::Op::Mark, &[("k", "cmd"), ("text", "cat")]);
        for (what, bytes, alive, prompt) in [
            ("a prompt", &b"abc def"[..], true, true),
            ("a shell that ended", b"abc def", false, false),
            ("a command", &ran, true, false),
            ("a program's screen", b"\x1b[?1049h", true, false),
        ] {
            let mut d = Desk::new(sheet, 20, 4, (400, 300), b"abc def");
            d.keys("\x1b");
            d.drag('b', 'e');
            d.print(bytes);
            assert_eq!(d.t.scrollback.running(), what == "a command", "premise");
            assert_eq!(alive && d.t.at_prompt(), prompt, "{what}: whether an object's verb may be typed");
            for act in ACTS {
                assert_eq!(d.t.clip(act, false, alive), None, "{what}, {act:?}");
                assert_eq!(d.note(), Some(Note::NoClipboard), "{what}, {act:?}");
            }
            for (act, note) in [(Act::Yank, Note::SpaceY), (Act::Paste, Note::SpaceP)] {
                assert_eq!((d.t.clip(act, true, alive), d.note()), (None, Some(note)), "{what}");
                assert_eq!(d.picked().unwrap(), "bc de", "it says so and changes nothing");
            }
            // Space y takes what is selected whatever became of the program.
            assert_eq!(d.t.clip(Act::ClipCopy, true, alive), Some(Clip::Copy(b"bc de".to_vec())), "{what}");
            assert_eq!((d.note(), d.picked()), (None, None), "and the selection has served");
            assert_eq!(d.t.clip(Act::ClipCopy, true, alive), Some(Clip::Copy(b"abc def".to_vec())), "the caret's row");
            let paste = d.t.clip(Act::ClipPaste, true, alive);
            assert_eq!(paste, prompt.then_some(Clip::Paste), "{what}");
            assert_eq!(d.note(), (!prompt).then_some(Note::NoPrompt), "{what}");
            assert!(d.t.insp().is_some(), "leaving is the session's to do");
            d.t.leave_inspection();
            assert!(ACTS.iter().all(|&a| d.t.clip(a, true, alive).is_none()), "nothing is inspected");
        }
    }

    #[test]
    fn a_copy_that_cannot_be_had_says_why_and_keeps_the_selection() {
        let sheet = &inst_sheet();
        let mut d = Desk::new(sheet, 20, 4, (400, 300), b"abc\r\n\r\nxyz");
        d.keys("\x1bk");
        assert_eq!((d.t.clip(Act::ClipCopy, true, true), d.note()), (None, Some(Note::NoText)), "an empty row");
        // More than a clipboard holds: a history past 1 MiB.
        let line = [&[b'm'; 1022][..], b"\r\n"].concat();
        let mut d = Desk::new(sheet, 1022, 4, (400, 300), b"");
        for _ in 0..1030 {
            seam_step(&mut d.t, &mut d.p, &mut d.v, &line);
        }
        d.keys("\x1bggvG");
        assert!(d.t.insp().unwrap().selection().is_some(), "premise");
        assert_eq!((d.t.clip(Act::ClipCopy, true, true), d.note()), (None, Some(Note::TooMuch)));
        assert!(d.t.insp().unwrap().selection().is_some());
    }

    #[test]
    fn a_programs_screen_is_read_when_asked_for_and_given_back() {
        const ESC: (u16, u32) = (1, 0x1b);
        const CTRL_SHIFT: u16 = 3;
        for sheet in sheets().iter() {
            // Its third row goes on into the fourth, which for a program with
            // its own screen are two rows all the same.
            let app = b"$ app\r\n\x1b[?1049h\x1b[Hmenu\r\n\r\nabcdefghijXYZ";
            let mut d = Desk::new(sheet, 10, 6, (400, 300), app);
            let shown = d.draw();
            assert!(!d.t.modal_key(ESC.0, ESC.1, 0, 1), "Esc is the program's");
            assert!(!d.t.modal_key(ESC.0, ESC.1, CTRL_SHIFT, 2) && !d.t.modal_key(ESC.0, ESC.1, CTRL_SHIFT, 0));
            assert!(d.t.modal_key(ESC.0, ESC.1, CTRL_SHIFT, 1));
            d.t.inspect();
            d.draw();
            let i = d.t.insp().unwrap();
            let (sb, n) = (&view(&d.t).scrollback, i.row_count());
            assert_eq!(i.text(sb, (n - 4, 0), (n - 1, 99)), "menu\n\nabcdefghij\nXYZ");
            assert_eq!(i.caret(), (n - 1, 3), "where the program's cursor is");
            // The program paints on; what is read stays.
            d.print(b"\x1b[2J\x1b[Hgone");
            d.keys("k0v$");
            assert_eq!(d.picked().unwrap(), "abcdefghij");
            assert_eq!(d.t.clip(Act::ClipCopy, true, true), Some(Clip::Copy(b"abcdefghij".to_vec())));
            // Escape lets go of a selection, and then of the screen.
            d.keys("v");
            assert_eq!(press(&mut d.t, "\x1b", sheet, &mut d.gs), Act::Escape);
            assert_eq!(press(&mut d.t, "3\x1b", sheet, &mut d.gs), Act::Nothing, "of a count too");
            assert_eq!(press(&mut d.t, "\x1b", sheet, &mut d.gs), Act::Insert);
            d.t.leave_inspection();
            d.print(b"\x1b[2J\x1b[Hmenu\r\n\r\nabcdefghijXYZ");
            d.up = 0;
            assert_eq!(d.draw(), shown, "the program's screen is as it was");
        }
    }

    #[test]
    fn a_programs_screen_has_nothing_of_the_transcripts_in_it() {
        let sheet = &inst_sheet();
        // The shell's line runs off the top, unfinished, inside an object.
        let mut bytes = Vec::new();
        beacon::wire::open(&mut bytes, beacon::wire::Op::Zone, &[("k", "output")]);
        beacon::wire::open(&mut bytes, beacon::wire::Op::Obj, &[("type", "path"), ("ref", "/x")]);
        bytes.extend_from_slice(&[b'w'; 47]);
        let mut d = Desk::new(sheet, 10, 4, (400, 300), &bytes);
        let mut app = Vec::new();
        d.p.feed(&mut d.v, b"\x1b[?1049h\x1b[2J\x1b[Hmenu", &mut app);
        let at = app.iter().position(|r| matches!(r, Record::Mode(ScreenMode::AltScreen))).expect("premise");
        let paint = app.split_off(at + 1);
        seam_send(&mut d.t, app);
        // Until the program has painted, what is shown is the shell's.
        d.t.inspect();
        let i = d.t.insp().unwrap();
        assert!(!i.app && i.object(&view(&d.t).scrollback).is_some(), "the shell's last frame");
        d.t.leave_inspection();
        seam_send(&mut d.t, paint);
        d.draw();
        d.t.inspect();
        let i = d.t.insp().unwrap();
        assert!(i.app);
        assert_eq!(i.yank(&view(&d.t).scrollback), "menu");
        assert_eq!(i.object(&view(&d.t).scrollback), None);
    }

    #[test]
    fn escape_ends_no_inspection_of_the_transcript() {
        let sheet = &inst_sheet();
        let mut d = Desk::new(sheet, 20, 4, (400, 300), b"abc");
        assert!(d.t.modal_key(1, 0x1b, 3, 1), "the same key begins one here");
        d.keys("\x1b");
        d.print(b"\x1b[?1049h\x1b[Hxyz");
        assert_eq!(press(&mut d.t, "\x1b", sheet, &mut d.gs), Act::Escape, "whatever has the screen since");
    }

    #[test]
    fn a_drag_selects_nothing_in_an_apps_screen() {
        let sheet = &inst_sheet();
        let mut d = Desk::new(sheet, 20, 6, (400, 300), b"before\r\n\x1b[?1049h\x1b[Habc def\r\nghi");
        assert!(!d.t.normal_screen_shown(), "premise");
        d.t.pointer((10, 10));
        d.down();
        assert!(!d.go((100, 100)) && d.t.insp().is_none());
        assert_eq!(d.up(), Release::Click(None));
        // Over an app's frame a reader's view is what is shown.
        let mut d = Desk::new(sheet, 20, 6, (400, 300), b"abc def\r\nghi");
        d.keys("\x1b");
        d.print(b"\x1b[?1049h\x1b[Hxyz");
        d.drag('b', 'e');
        assert_eq!(d.picked().unwrap(), "bc de");
    }

    #[test]
    fn a_mouse_gives_up_a_search_text_and_moves_nothing() {
        for sheet in sheets().iter() {
            let mut d = Desk::new(sheet, 20, 4, (400, 300), b"");
            for i in 0..60 {
                d.print(alloc::format!("line {i}{}\r\n", if i == 7 { "#" } else { "" }).as_bytes());
            }
            for drag in [false, true] {
                d.keys("\x1b/line 7");
                assert!(d.t.search());
                d.draw();
                let (up, i) = (d.up, d.spot('#'));
                assert!(up > 0, "premise: the view went to the match");
                if drag {
                    d.t.pointer(i);
                    d.down();
                    d.go((0, i.1));
                    d.up();
                    assert_eq!(d.picked().unwrap(), "line 7#");
                } else {
                    d.click(i);
                    assert_eq!(d.caret(), (7, 6));
                }
                assert_eq!(d.t.insp().unwrap().asking(), None);
                assert_eq!(d.up, up, "what is pressed on stays there");
                assert_eq!(d.spot('#'), i);
                // One that is not over yet.
                d.keys("\x1b/line 5");
                let j = d.spot('#');
                d.click(j);
                assert!(!d.t.search(), "nothing is looked for any more");
                assert_eq!(d.caret(), (7, 6));
                d.keys("\x1bi");
                d.t.leave_inspection();
                d.up = 0;
                d.draw();
            }
        }
    }

    #[test]
    fn a_press_ends_with_what_it_was_on() {
        let sheet = &inst_sheet();
        let ends: [(&str, fn(&mut Desk)); 5] = [
            ("scaling", |d| d.t.invalidate_heights()),
            ("entering", |d| assert!(d.t.inspect())),
            ("leaving", |d| d.t.leave_inspection()),
            ("resizing", |d| d.t.resize(30, 6)),
            ("theming", |d| {
                let pal = libhalcyon::theme::daylight_palette();
                d.t.set_palette(pal, pal)
            }),
        ];
        for (what, end) in ends {
            for inspected in [false, true] {
                let mut d = Desk::new(sheet, 20, 6, (400, 300), b"abc def\r\nghi");
                if inspected {
                    d.keys("\x1b");
                }
                let (b, e) = (d.spot('b'), d.spot('e'));
                d.t.pointer(b);
                d.down();
                end(&mut d);
                d.draw();
                assert!(!d.go(e), "{what}");
                assert_eq!(d.up(), Release::Nothing, "{what}");
                assert_eq!(d.picked(), None, "{what}");
            }
        }
        // A button that comes up here went down elsewhere.
        let mut d = Desk::new(sheet, 20, 6, (400, 300), b"abc");
        assert_eq!(d.up(), Release::Nothing);
        d.down();
        assert_eq!(d.up(), Release::Nothing, "nobody has said where the pointer is");
    }

    #[test]
    fn a_point_between_two_blocks_is_on_the_nearer_one() {
        for sheet in sheets().iter() {
            let mut d = Desk::new(sheet, 40, 4, (400, 900), b"");
            for i in 0..12 {
                let kind = ["output", "prompt"][i % 2];
                d.print(alloc::format!("\x1b]1936;v1;zone;k={kind}\x1b\\{kind} {i}\r\n\x1b]1936;v1;/zone\x1b\\").as_bytes());
            }
            d.keys("\x1b");
            let lines = view_lines(&mut d.t, sheet, &mut d.gs);
            let gs = &mut d.gs;
            let Reader { i, still: t, .. } = &**d.t.reader.as_ref().unwrap();
            let block = |row: usize| i.place(&t.scrollback, row).unwrap().0;
            let mut gaps = 0;
            for l in lines.windows(2) {
                let (end, next) = (l[0].1 + l[0].2, l[1].1);
                if next - end < 3 || block(l[0].0) == block(l[1].0) {
                    continue;
                }
                for y in end..next {
                    let (up, down) = (y - (end - 1), next - y);
                    let lay = |w: Want<'_>, gs: &mut GlyphSource| t.lay_want(w, t.painted.width, sheet, gs);
                    let row = i.pos_at(&t.scrollback, &t.frame, (0, y), sheet, gs, lay).unwrap().0;
                    assert!(row == l[0].0 && up <= down || row == l[1].0 && down <= up, "{y} between {end} and {next}: {row}");
                }
                gaps += 1;
            }
            assert!(gaps > 2, "{lines:?}");
        }
    }

    #[test]
    fn every_character_shown_is_under_its_own_point() {
        // Wrapped and preformatted lines, a table, an empty line, a history
        // whose blocks have gaps between them.
        let body = b"\x1b]1936;v1;zone;k=output\x1b\\one\r\n\x1b]1936;v1;/zone\x1b\\\x1b]1936;v1;zone;k=prompt\x1b\\$ go\r\n\x1b]1936;v1;/zone\x1b\\\x1b]1936;v1;zone;k=output\x1b\\a line that is far too long for so narrow a view as this one is\r\n\r\n\x1b]1936;v1;pre\x1b\\let x\r\n  = 1;\r\n\x1b]1936;v1;/pre\x1b\\\x1b]1936;v1;table;cols=ll\x1b\\\x1b]1936;v1;row\x1b\\\x1b]1936;v1;cell\x1b\\rs\x1b]1936;v1;/cell\x1b\\  \x1b]1936;v1;cell\x1b\\tu\x1b]1936;v1;/cell\x1b\\\x1b]1936;v1;/row\x1b\\\r\n\x1b]1936;v1;/table\x1b\\\x1b]1936;v1;/zone\x1b\\z";
        for sheet in sheets().iter() {
            let mut d = Desk::new(sheet, 70, 6, (260, 700), body);
            d.keys("\x1b");
            let gs = &mut d.gs;
            let Reader { i, still: t, .. } = &**d.t.reader.as_ref().unwrap();
            let sb = &t.scrollback;
            let mut seen = 0;
            for row in 0..i.row_count() {
                let (part, item, sub) = i.place(sb, row).unwrap();
                let want = Want { part, block: i.block(sb, part).unwrap(), view: View::ALL, row: None };
                let laid = t.lay_want(want, t.painted.width, sheet, gs);
                let key = i.key_of(sb, part).unwrap();
                let top = t.frame.iter().find(|f| f.0 == key).unwrap().1;
                let len = i.text(sb, (row, 0), (row, 999)).chars().count();
                for n in 0..crate::extent::lines(&laid) {
                    if crate::extent::row_on(&laid, n) != (item, sub) {
                        continue;
                    }
                    for col in 0..=len {
                        let Some(s) = crate::extent::span_on(&laid, n, col, col + 1, sheet, gs) else {
                            continue;
                        };
                        for (x, y) in [(s.x, s.y), (s.x + s.w - 1, s.y + s.h - 1)] {
                            let lay = |w: Want<'_>, gs: &mut GlyphSource| t.lay_want(w, t.painted.width, sheet, gs);
                            let at = i.pos_at(sb, &t.frame, (x, top + y), sheet, gs, lay);
                            assert_eq!(at, Some((row, col)), "at {x},{y}");
                        }
                        seen += 1;
                    }
                }
            }
            assert!(seen > 90, "{seen}");
        }
    }

    #[test]
    fn a_theme_change_reaches_what_is_inspected() {
        let (mut t, ..) = seam_tile(12, 4, b"text");
        t.inspect();
        let old = libhalcyon::theme::daylight_palette();
        let mut new = old;
        new.fg = 0xff01_0203;
        t.set_palette(old, new);
        assert!(t.insp().unwrap().tail().styles.iter().all(|s| s.fg != old.fg));
    }

    // A seam tile of `cols` x `rows` showing `bytes`. The vt is born in the
    // tile's palette, as a kaua-term is in its host's: the reflow's padding is
    // the default ink, so both sides must mean the same ink by it.
    fn seam_tile(cols: usize, rows: usize, bytes: &[u8]) -> (Tile, kaua_term::Producer, vt::Vt) {
        let mut v = vt::Vt::with_palette(cols, rows, libhalcyon::theme::daylight_palette());
        v.set_capture_events(true);
        let mut p = kaua_term::Producer::new(&v);
        let mut t = Tile::new(cols, rows, libhalcyon::theme::daylight_palette());
        seam_step(&mut t, &mut p, &mut v, bytes);
        (t, p, v)
    }

    fn whole(t: &Tile) -> String {
        let i = t.insp().unwrap();
        i.text(&view(t).scrollback, (0, 0), (i.row_count(), 0))
    }

    /// Columns a wide glyph takes beyond its first, and those it does not fit,
    /// are no text, on the screen or in the history, at every width.
    #[test]
    fn wide_text_is_copied_and_found_as_it_was_printed() {
        let sheet = &inst_sheet();
        let mut gs = GlyphSource::new_vendored(512);
        // The last line has a space where a row may end, a real one.
        let lines = ["日本語 ok", "a日本", "日本語中文字", "ab 日 本", "中", "x"];
        let mut left_over = 0;
        for cols in 2..16 {
            for rows in [2, 4, 40] {
                let (mut t, ..) = seam_tile(cols, rows, (lines.join("\r\n") + "\r\n$").as_bytes());
                left_over += t.grid.cells().iter().filter(|c| c.left_over()).count();
                t.inspect();
                assert_eq!(whole(&t), lines.join("\n") + "\n$", "{cols}x{rows}");
                for (text, at) in [("日本語 ok", 0), ("語 o", 0), ("語中文", 2), (" 日 ", 3)] {
                    press(&mut t, &alloc::format!("G0/{text}\n"), sheet, &mut gs);
                    while t.insp().unwrap().searching() {
                        t.search();
                    }
                    let i = t.insp_mut().unwrap();
                    assert_ne!(i.take_note(), Some(Note::NoMatch), "{text:?} in {cols}x{rows}");
                    assert_eq!(i.caret().0, at, "{text:?} in {cols}x{rows}");
                }
                // By characters: one key a glyph, both its columns the caret's.
                press(&mut t, "gg0", sheet, &mut gs);
                let mut wide = Vec::new();
                for _ in 0..3 {
                    let i = t.insp().unwrap();
                    let (a, b) = i.caret_cols(&view(&t).scrollback);
                    wide.push(i.text(&view(&t).scrollback, (0, a), (0, b - 1)));
                    assert!(b - a >= 2, "{a}..{b} in {cols}x{rows}");
                    press(&mut t, "l", sheet, &mut gs);
                }
                assert_eq!(wide, ["日", "本", "語"], "{cols}x{rows}");
            }
        }
        assert!(left_over > 0, "premise: some did not fit");
    }

    /// The line that ls-halcyon-transcript prints, and what it wants of it: text as
    /// macOS spells it is found and copied in whole characters.
    #[test]
    fn text_in_parts_is_copied_and_found_in_whole_characters() {
        let (sheet, mut gs) = (&inst_sheet(), GlyphSource::new_vendored(512));
        let (mut t, ..) = seam_tile(40, 4, "qqz cafe\u{301} \u{1112}\u{1161}\u{11ab} end".as_bytes());
        t.inspect();
        let text = whole(&t);
        assert_eq!((text.as_str(), text.len()), ("qqz caf\u{e9} \u{d55c} end", 17));
        press(&mut t, "gg0/end\n", sheet, &mut gs);
        while t.insp().unwrap().searching() {
            t.search();
        }
        assert_eq!(t.insp().unwrap().caret(), (0, 12), "the accent takes no column, the syllable two");
    }

    #[test]
    fn a_wide_line_is_the_same_text_after_any_resizes() {
        let line = "日本語 ok 中a文字 b";
        for (from, over) in [(20, [3, 7, 5]), (5, [20, 2, 9]), (3, [4, 3, 20]), (7, [2, 7, 6])] {
            let (mut t, mut p, mut v) = seam_tile(from, 30, (String::from(line) + "\r\n$").as_bytes());
            for cols in over {
                t.resize(cols, 30);
                seam_send(&mut t, seam_resized(&mut p, &mut v, cols, 30));
                t.inspect();
                assert_eq!(whole(&t), String::from(line) + "\n$", "{from} over {over:?} at {cols}");
                t.leave_inspection();
            }
        }
    }

    /// Where the session sends a key: to the reader, else to the program.
    fn typed(t: &mut Tile, key: (u16, u32, u16, u32)) -> bool {
        !t.modal_key(key.0, key.1, key.2, key.3) && kaua_term::key::map_key(key.0, key.1, key.2, key.3).is_some()
    }

    /// Objects that stand side by side, whose text begins with what belongs to
    /// the character before: the cell a wide glyph left over, an accent.
    #[test]
    fn every_object_on_a_row_is_reached_whatever_it_begins_with() {
        use crate::inspect::Motion;
        let o = |r: &str, s: &str| alloc::format!("\x1b]1936;v1;obj;type=path;ref={r}\x1b\\{s}\x1b]1936;v1;/obj\x1b\\");
        for (cols, first, second) in [(4, "abc", "\u{65e5}\u{672c}"), (40, "abc", "\u{65e5}\u{672c}"), (4, "ab", "cde")] {
            let row = [o("/a", first), o("/b", second), alloc::string::String::from(" "), o("/c", "cc")].concat();
            let text = alloc::format!("\x1b]1936;v1;zone;k=output\x1b\\{row}\r\n\x1b]1936;v1;/zone\x1b\\$");
            let (mut t, ..) = seam_tile(cols, 6, text.as_bytes());
            t.inspect();
            let Reader { i, still, .. } = &mut **t.reader.as_mut().unwrap();
            let sb = &still.scrollback;
            i.go_row(sb, 1);
            for (m, want) in [(Motion::NextObject, ["/a", "/b", "/c"]), (Motion::PrevObject, ["/c", "/b", "/a"])] {
                for (k, name) in want.iter().enumerate() {
                    if k > 0 {
                        i.go(sb, m, 1);
                    }
                    assert_eq!(i.object(sb).map(|o| o.3), Some(*name), "{cols} columns, {m:?}");
                    assert!(i.on_objects_start(sb));
                }
            }
        }
    }

    #[test]
    fn a_held_key_that_ends_an_inspection_reaches_no_program() {
        let sheet = &inst_sheet();
        let mut gs = GlyphSource::new_vendored(512);
        for (over_app, end) in [(true, (1, 0x1b)), (true, (23, 'i' as u32)), (false, (23, 'i' as u32))] {
            let (mut t, mut p, mut v) = seam_tile(8, 4, b"a\r\n$");
            if over_app {
                seam_step(&mut t, &mut p, &mut v, b"\x1b[?1049happ");
            }
            assert!(!typed(&mut t, (1, 0x1b, 3, 1)));
            t.inspect();
            assert!(!t.begins(1, 0x1b, 0, 1), "one is on");
            assert!(!typed(&mut t, (end.0, end.1, 0, 1)));
            assert_eq!(t.inspect_key((end.0, end.1, 0, 1), 1, sheet, &mut gs), Act::Insert);
            t.leave_inspection();
            for _ in 0..3 {
                assert!(!typed(&mut t, (end.0, end.1, 0, 2)), "{end:?} is still down");
                assert!(!t.begins(end.0, end.1, 0, 2));
            }
            // Another key meanwhile is the program's, and so is this one's next press.
            assert!(typed(&mut t, (30, 'a' as u32, 0, 1)));
            assert!(typed(&mut t, (30, 'a' as u32, 0, 2)));
            assert!(!typed(&mut t, (end.0, end.1, 0, 0)));
            if over_app || end.1 != 0x1b {
                assert!(typed(&mut t, (end.0, end.1, 0, 1)), "{end:?} pressed again");
                assert!(typed(&mut t, (end.0, end.1, 0, 2)));
            }
        }
        // A release lost: the next press settles whose it is.
        let mut h = crate::input::HeldKey::default();
        assert!(h.takes(23, 1, false, true) && h.takes(23, 2, false, false));
        assert!(!h.takes(23, 1, false, false) && !h.takes(23, 2, false, false));
        // It is still down when the mouse begins an inspection.
        assert!(h.takes(23, 2, false, true), "what is read has every key");
    }

    #[test]
    fn a_selection_comes_back_when_no_copy_was_made_of_it() {
        let sheet = &inst_sheet();
        for (then, back) in [("", true), ("up", true), ("l", false), ("v", false), ("\u{1b}", false)] {
            for taken in [false, true] {
                let mut d = Desk::new(sheet, 20, 6, (400, 300), b"abc def\r\n$");
                d.t.inspect();
                d.keys("gg0lvll");
                let was = d.t.insp().unwrap().selection();
                assert!(was.is_some(), "premise");
                assert_eq!(d.t.clip(Act::ClipCopy, true, true), Some(Clip::Copy(b"bc ".to_vec())));
                assert_eq!(d.t.insp().unwrap().selection(), None, "it goes with the copy");
                if then == "up" {
                    // The copy's own key comes up.
                    let mut gs = GlyphSource::new_vendored(512);
                    d.t.inspect_key((21, 'y' as u32, 0, 0), 1, sheet, &mut gs);
                } else {
                    d.keys(then);
                }
                let now = d.t.insp().unwrap().selection();
                let i = d.t.insp_mut().unwrap();
                assert_eq!(i.taken(taken), back && !taken, "{then:?}");
                assert_eq!(i.selection(), if back && !taken { was } else { now }, "{then:?}");
                assert!(!i.taken(false), "once");
            }
        }
    }

    /// The console renderer's `view` places its image while its own output
    /// zone is open, so the image's block stands before one with a lower id.
    #[test]
    fn a_click_after_an_image_lands_where_it_was_made() {
        let sheet = &inst_sheet();
        let mut gs = GlyphSource::new_vendored(512);
        let mut t = Transcript::new(libhalcyon::theme::daylight_palette());
        for (text, image) in [("before\r\n", false), ("caption\r\n", true), ("after\r\n", false)] {
            t.feed(b"\x1b]1936;v1;zone;k=output\x1b\\");
            t.feed(text.as_bytes());
            assert!(!image || t.inject_image(20, 10, vec![0xff00_ff00; 200]));
            t.feed(b"\x1b]1936;v1;/zone\x1b\\");
        }
        assert!(!t.frozen_blocks().iter().is_sorted_by_key(|b| b.id), "premise");
        let i = Inspection::new(&t, crate::layout::pending_block(&[], &t.open_block().styles), (0, 0, 0));
        let (mut frame, mut y) = (Vec::new(), 0);
        for b in t.frozen_blocks() {
            let h = layout_block(b, 400, sheet, &mut gs).height;
            frame.push((b.id, y, h));
            y += h;
        }
        for (n, &(id, top, h)) in frame.iter().enumerate() {
            let at = (20, top + h / 2);
            let p = i.pos_at(&t, &frame, at, sheet, &mut gs, |w, gs| layout_block(w.block, 400, sheet, gs)).unwrap();
            assert_eq!(i.place(&t, p.0).unwrap().0, Part::Frozen(n), "block {n}, id {id}");
        }
    }

    #[test]
    fn a_press_ends_with_the_size_it_was_made_at() {
        let sheet = &inst_sheet();
        let mut d = Desk::new(sheet, 20, 6, (400, 300), b"alpha\r\nbravo\r\n$");
        d.t.surface((400, 300));
        for (size, ends) in [((400, 300), false), ((800, 300), true), ((800, 301), true)] {
            let at = d.spot('b');
            d.now += 1_000 * MS;
            d.t.pointer(at);
            d.down();
            d.t.surface(size);
            assert_eq!(d.up() == Release::Nothing, ends, "{size:?}");
        }
    }

    #[test]
    fn a_reader_does_not_wait_for_the_programs_frame() {
        let mut t = tile();
        t.apply(Record::Control(Control::SyncBegin));
        assert!(t.holds(T_NS) && t.waits(), "premise: the live screen waits");
        t.inspect();
        assert!(!t.holds(T_NS + 1) && !t.waits());
        t.leave_inspection();
        assert!(t.waits() && t.holds(T_NS + 2), "the program's frame is still open");
    }

    /// The mirror cuts its grid at every size it is told, the producer only at the last that it
    /// finds; its replies and what is said come between, and an app has the screen for a while.
    /// No row is counted twice or lost: when all has arrived the screen is the producer's, and
    /// the history and the screen have every line once.
    #[test]
    fn however_sizes_and_replies_cross_every_line_is_there_once() {
        let [mut coalesced, mut behind, mut apps, mut lines] = [0; 4];
        for seed in 1..=150u32 {
            let mut rng = seed.wrapping_mul(0x9E37_79B9) | 1;
            let mut next = |k: u32| {
                rng ^= rng << 13;
                rng ^= rng >> 17;
                rng ^= rng << 5;
                (rng >> 7) % k
            };
            let (mut t, mut p, mut v) = seam_tile(8, 5, b"");
            // What the producer has sent and is not read yet, and the sizes it was not told yet.
            let mut wire: VecDeque<Record> = VecDeque::new();
            let mut asked: Vec<(usize, usize)> = Vec::new();
            let (mut said, mut app) = (0, false);
            for _ in 0..40 {
                match next(6) {
                    0 | 1 => {
                        let size = ([4, 8, 13][next(3) as usize], 2 + next(5) as usize);
                        if size != t.grid.dims() {
                            t.resize(size.0, size.1);
                            asked.push(size);
                        }
                    }
                    2 if !asked.is_empty() => {
                        coalesced += (asked.len() > 1) as i32;
                        let (c, r) = asked.pop().unwrap();
                        asked.clear();
                        wire.extend(seam_resized(&mut p, &mut v, c, r));
                    }
                    3 if next(4) == 0 => {
                        app = !app;
                        apps += app as i32;
                        let bytes: &[u8] = if app { b"\x1b[?1049h\x1b[2J\x1b[Hmenu\r\nitem" } else { b"\x1b[?1049l" };
                        let mut out = Vec::new();
                        p.feed(&mut v, bytes, &mut out);
                        wire.extend(out);
                    }
                    3 | 4 if !app => {
                        let mut out = Vec::new();
                        for _ in 0..1 + next(4) {
                            p.feed(&mut v, alloc::format!("{said}:{}\r\n", "x".repeat(next(20) as usize)).as_bytes(), &mut out);
                            said += 1;
                        }
                        wire.extend(out);
                    }
                    _ => {
                        for _ in 0..1 + next(3) {
                            if let Some(rec) = wire.pop_front() {
                                seam_send(&mut t, vec![rec]);
                            }
                        }
                    }
                }
                behind += (!wire.is_empty()) as i32;
                assert!(t.over() <= t.grid.dims().1);
            }
            if app {
                let mut out = Vec::new();
                p.feed(&mut v, b"\x1b[?1049l", &mut out);
                wire.extend(out);
            }
            if let Some((c, r)) = asked.pop() {
                wire.extend(seam_resized(&mut p, &mut v, c, r));
            }
            seam_send(&mut t, wire.into_iter().collect());
            assert_eq!((t.scrollback.rows_here(), t.scrollback.rewraps() % 2), (0, 0), "seed {seed}: nothing is on its way");
            assert_eq!(t.scrollback.rows_left(), t.scrollback.rows_scrolled(), "seed {seed}");
            t.inspect();
            let text = whole(&t);
            let heads: Vec<usize> = text.lines().filter_map(|l| l.split_once(':')?.0.parse().ok()).collect();
            assert_eq!(heads, (0..said).collect::<Vec<_>>(), "seed {seed}: {text:?}");
            lines += said as i32;
        }
        assert!(coalesced > 50 && behind > 500 && apps > 50 && lines > 2000, "premise: {coalesced} {behind} {apps} {lines}");
    }
}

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

use alloc::collections::{BTreeMap, BTreeSet, VecDeque};
use alloc::string::String;
use alloc::vec::Vec;

use crate::grid::Grid;
use crate::layout::{
    blank_line, caret_in_block, lay, lay_again, paint_ground, paint_over, Edge, LaidBlock, LaidLine, Lead, Piece, Sheet, View,
};
use crate::inks::Inks;
use crate::menu::{hit_run, obj_of, run_rect};
use crate::raster::{GlyphSource, FACE_BODY, FACE_MONO};
use crate::transcript::{
    Block, Item, LineAt, SpanMap, SpanTag, Transcript, DEFAULT_MAX_BLOCKS, DEFAULT_MAX_COST,
    DEFAULT_MAX_LINES_PER_BLOCK,
};
use cartoon::{Canvas, Cartoon, Op};
use kaua_term::{Control, Record, ScreenMode};
use vt::{Palette, ATTR_ITALIC, ATTR_REVERSE, ATTR_UNDERLINE};

/// A history that stops growing keeps at least this much: a terminal that has just
/// begun has something to scroll back to.
const STILL_MIN_COST: usize = 64 << 10;

/// PL-4b-ii: a render's cached proportional live tail -- the laid live block,
/// the per-grid-row provenance `(item, row within the item, start column)`
/// (the row is `usize::MAX` for a plain line; a rebuilt table's rows and a
/// pre's lines share one item and differ by row), and the tail's screen-y --
/// that a click inverts through (`Tile::live_laid`).
type LiveLaid = (LaidBlock, Vec<(usize, usize, usize)>, i32);

/// x, y, w, h.
type Rect = (i32, i32, i32, i32);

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
#[derive(Clone, Copy, Default)]
struct Painted {
    width: i32,
    /// The id of the block that was open.
    open: u64,
    /// The rows that had left the grid, and the cut they were counted in.
    left: u64,
    cut: u64,
}

#[derive(Clone, Copy)]
enum Place {
    /// A line of the history.
    Line(LineAt),
    /// The line of a row of the live grid: the row's number among all that
    /// leave the grid, and the cut it was counted in (`Transcript::rewraps`).
    Row { nth: u64, cut: u64 },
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
    let line = |l: &LaidLine| Piece { item: l.src_item, row: l.src_row, col: first_col(l), y: l.y, h: l.h, picture: false };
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
    /// The tail's block, if a picture among its cells asks for them again.
    live_b: Option<Block>,
    /// A grid row -> (logical line, row in it, start column).
    prov: Vec<(usize, usize, usize)>,
    /// Where the history ends, and how far behind that the tail begins.
    total: i32,
    tail_gap: i32,
    height: i32,
}

/// Of a flow, the blocks that were asked where their rows lie: by their keys.
struct Seen<'a> {
    flow: &'a Flow,
    laid: BTreeMap<u64, LaidBlock>,
}

/// One block's place in the tile's flow.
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
}

pub struct Tile {
    pub grid: Grid,
    /// The palette that the terminal's host writes in, while it is behind.
    inks: Inks,
    pub media: crate::inlinecache::InlineCache,
    pub scrollback: Transcript,
    /// What history and images may take together, and what they took when they
    /// were told to stop growing, each.
    allowance: usize,
    stopped: Option<(usize, usize)>,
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
    /// layout depends on its content, the width, what the block before it left
    /// (`from`) and what comes behind it (`lead`), so a few bytes per block are
    /// enough to position every block without laying it out -- a render then
    /// lays out ONLY the blocks that intersect the view. The old whole-history
    /// layout was a transient of ~1.8x the retained bytes, outside every
    /// budget: one tile with ~20K rows of history ended the whole session at
    /// its next paint. `Block::rev` counts what a block still takes after its
    /// freeze: its zone's rows as they leave the screen, a late exit mark.
    heights: VecDeque<Stand>,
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
        self.inks.turn(new);
        self.grid.remap_palette(old, new);
        self.scrollback.remap_palette(old, new);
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
            whole: false,
            resize_acked: false,
            screen_pending: false,
            heights: VecDeque::new(),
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

    /// The key that the last render placed the block at `index` under.
    pub fn key_painted(&self, index: usize) -> Option<u64> {
        let id = match index {
            usize::MAX => self.scrollback.open_block().id,
            _ => self.scrollback.frozen_blocks().get(index)?.id,
        };
        Some(if id == self.painted.open { u64::MAX } else { id })
    }

    /// The object at a point of the last picture, as (type, ref), and where its
    /// run is on it.
    pub fn object_at(&self, x: i32, y: i32, sheet: &Sheet, gs: &mut GlyphSource) -> Option<(Rect, (&str, &str))> {
        let (key, by) = self.hit(y)?;
        let ((rx, ry, rw, rh), obj) = if key == GRID_KEY {
            self.grid_click(x, y - by)?
        } else {
            let index = self.block_painted(key)?;
            let at = y - by;
            let laid = self.lay_painted(index, sheet, gs, View::Rows(at, at + 1), None)?;
            let (item, row, obj) = hit_run(&laid, x, at)?;
            // All of the run: it can go on below or above the line that was hit.
            let laid = self.lay_painted(index, sheet, gs, View::NONE, Some((item, row)))?;
            (run_rect(&laid, item, row, obj)?, obj_of(&self.scrollback, index, obj)?)
        };
        Some(((rx, by + ry, rw, rh), obj))
    }

    /// The block at `index`, laid as the last render laid it: of it what `view`
    /// says, and the source row `row` (`layout::lay`).
    pub fn lay_painted(&self, index: usize, sheet: &Sheet, gs: &mut GlyphSource, view: View,
        row: Option<(usize, usize)>) -> Option<LaidBlock> {
        let b = self.block_at(index)?;
        let at = self.heights.iter().find(|s| s.id == b.id)?;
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
    fn lay_tail(&self, b: &Block, width: i32, sheet: &Sheet, gs: &mut GlyphSource, view: View) -> LaidBlock {
        let top = Edge::default();
        let from = self.heights.back().filter(|_| !self.pinned).map_or(&top, |at| &at.to);
        lay(b, width, sheet, gs, Some(&self.media), from, &Lead::default(), None, view, None).0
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
    /// mark, by a selection's list, by `prov`.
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

    /// The screen's row `r` (empty if there is none).
    fn screen_row(&self, r: usize) -> &[vt::Cell] {
        self.grid.row(r.saturating_add(self.over()))
    }

    /// The row of the screen that its cursor is on; the first, if that row has
    /// left.
    pub fn cursor_row(&self) -> usize {
        self.grid.cursor().0.saturating_sub(self.over())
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

    /// The rows that left the screen since the last render. None after a re-cut,
    /// when a row of the picture is no row of the grid.
    fn left_since(&self) -> Option<usize> {
        let (p, cut) = (self.painted, self.scrollback.rewraps());
        let n = self.scrollback.first_row().checked_sub(p.left)?;
        (cut == p.cut && (n == 0 || cut % 2 == 0)).then_some(n as usize)
    }

    /// H-4d: the span a grid cell was written under (None: no obj).
    fn grid_tag(&self, r: usize, c: usize) -> Option<SpanTag> {
        let cell = *self.screen_row(r).get(c)?;
        let t = self.spans.get(cell.span)?;
        if t.obj == 0 {
            None
        } else {
            Some(t)
        }
    }

    /// The obj runs on live-grid row `r`, keyed by their start column + 1
    /// (a row-unique u16, the grid's analogue of a block's obj index): the
    /// virtual trailing block's `runs_on_row`, but for an object that another
    /// one inside it cuts in two: here each piece is a run.
    pub fn grid_runs(&self, r: usize) -> Vec<u16> {
        let row = self.screen_row(r);
        let mut runs = Vec::new();
        let mut c = 0;
        while c < row.len() {
            match self.grid_tag(r, c) {
                None => c += 1,
                Some(t) => {
                    runs.push((c as u16).saturating_add(1));
                    while c < row.len() && self.grid_tag(r, c) == Some(t) {
                        c += 1;
                    }
                }
            }
        }
        runs
    }

    /// A grid run by key: (start col, cols, its span).
    pub fn grid_run(&self, r: usize, key: u16) -> Option<(usize, usize, SpanTag)> {
        let start = (key as usize).checked_sub(1)?;
        let t = self.grid_tag(r, start)?;
        let n = (start..).take_while(|&c| self.grid_tag(r, c) == Some(t)).count();
        Some((start, n, t))
    }

    /// The (type, resolved ref) a grid run presents.
    pub fn grid_run_obj(&self, r: usize, key: u16) -> Option<(&str, &str)> {
        let (_, _, t) = self.grid_run(r, key)?;
        self.scrollback.obj_in_block(t.block, t.obj)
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

    /// The tail-relative display rect (x, y, w, h) of grid run (r, key): the
    /// proportional x-extent + laid-line y/h from the cached layout, none while
    /// the grid holds an app's frame. A soft-wrapped run reports its FIRST laid piece (this rect only
    /// rides the menu-witness say line; the menu anchors at the pointer). None
    /// when the cell carries no run.
    pub fn grid_run_rect(&self, r: usize, key: u16) -> Option<Rect> {
        let (c0, n, _) = self.grid_run(r, key)?;
        self.painted_rect(r + self.left_since()?, c0, n)
    }

    /// The same for the `n` cells from `c0` on of row `r` of the painted grid.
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
            let x0 = line_col_x(line, aa);
            let x1 = line_col_x(line, bb);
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
        self.stopped = stop.then(|| (self.scrollback.stored_cost().max(STILL_MIN_COST), self.media.bytes()));
        self.share_out();
    }

    fn share_out(&mut self) {
        let half = self.allowance / 2;
        let (text, images) = self.stopped.unwrap_or((half, half));
        let cost = half.min(text);
        if cost != self.scrollback.max_cost() {
            if cost < half {
                self.scrollback.hold_max_cost(cost);
            } else {
                self.scrollback.set_max_cost(cost);
            }
        }
        if self.media.set_limit(half.min(images)) { self.heights.clear(); }
    }

    /// TC-1b (HALCYON 14.13): the user's Super+K -- forget this tile's
    /// history and nothing else. What the span ring names survives as husks
    /// -- a superset of what the live cells resolve, as it must be: a diff in
    /// flight and a hidden main screen carry older serials -- and an inline
    /// image stays while an object that survived names it. The pin goes with
    /// the history it pinned against, and the last frame's placements with
    /// the blocks they placed.
    pub fn forget_history(&mut self) {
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
        if !self.media.insert(id, w, h, argb) { return false; }
        self.heights.clear();
        self.scrollback.seq = self.scrollback.seq.wrapping_add(1);
        true
    }

    /// The record -> model dispatch (14.11.2).
    pub fn apply(&mut self, rec: Record) {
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
                }
                self.held_row_landed();
            }
            Record::ScrollOff { mut rows, wrapped } => {
                self.rows_came = true;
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
    }

    /// Bring a Normal-mode list and its selection current
    /// (`select::refresh`, the screen's rows trailing), and start each end
    /// the rebase could not follow again on the screen's cursor row, the
    /// prompt.
    pub fn refresh_selected(
        &self,
        flat: &mut crate::select::Rows,
        flat_seq: &mut u64,
        mut sel: Option<&mut crate::select::Sel>,
    ) {
        let rows = self.grid.dims().1;
        let lost = crate::select::refresh(&self.scrollback, Some(rows), flat, flat_seq, sel.as_deref_mut());
        if let Some(s) = sel {
            if lost.0 || lost.1 {
                s.regrid(lost, self.cursor_row(), flat.len());
            }
        }
    }

    /// Resize under a Normal-mode selection over `flat` (current as of
    /// `flat_seq`). A width change re-cuts every line, so no grid row keeps
    /// its text; a height change keeps each row's text and slides the window
    /// (`vt::reflow` keeps the cursor row) by the rows it drops off the top.
    /// An end whose row lost its text -- any grid row at a width change, a
    /// row slid past or cut off at a height change -- starts again on the
    /// grid's cursor row, the prompt; any other grid end slides with its
    /// row. The ends are judged on the list brought current first: a stale
    /// one can hold a row that has since left.
    pub fn resize_selected(
        &mut self,
        cols: usize,
        rows: usize,
        flat: &mut crate::select::Rows,
        flat_seq: &mut u64,
        mut sel: Option<&mut crate::select::Sel>,
    ) {
        let old_cols = self.grid.dims().0;
        self.refresh_selected(flat, flat_seq, sel.as_deref_mut());
        let at = sel.as_ref().map(|s| s.grid_rows());
        let left = self.scrollback.first_row();
        self.resize(cols, rows);
        let shed = usize::try_from(self.scrollback.first_row().saturating_sub(left))
            .unwrap_or(usize::MAX);
        let shown = rows.saturating_sub(self.over());
        self.refresh_selected(flat, flat_seq, sel.as_deref_mut());
        if let (Some(s), Some((c, a))) = (sel, at) {
            let lost = |g: usize| cols != old_cols || g < shed || g - shed >= shown;
            let kept = |g: Option<usize>| g.filter(|&g| !lost(g)).map(|g| g - shed);
            s.slide((kept(c), kept(a)), flat.len());
            s.regrid((c.is_some_and(lost), a.is_some_and(lost)), self.cursor_row(), flat.len());
        }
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

    /// Whether a key goes to the transcript's Normal mode, not the program:
    /// while the grid shows the normal screen, a press or a repeat in Normal
    /// mode (`in_normal`), and in Insert only Esc's press, which enters it.
    pub fn modal_key(&self, in_normal: bool, rune: u32, value: u32) -> bool {
        self.normal_screen_shown() && value >= 1 && (in_normal || (rune == 0x1b && value == 1))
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
        self.grid.cursor().2 && !(inst && self.fate != crate::chrome::Fate::Live)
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
    /// its end.
    fn flow(&mut self, w: usize, viewh: i32, ended: i32, sheet: &Sheet, gs: &mut GlyphSource) -> Flow {
        let widthi = w as i32;
        // PL-4: the live grid renders PROPORTIONALLY as the normal-mode tail
        // (HALCYON 14.13) -- its soft-wrapped rows joined into logical lines
        // and re-wrapped at the tile width, replacing the fixed mono grid.
        // Laid only through the content rows so a screen of trailing blanks
        // below the prompt is not painted (the bottom-anchored view would else
        // float the prompt mid-tile). `prov` maps a grid row -> (logical line,
        // start col).
        let (live_b, prov) = self.live_block();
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
            self.laid_last += self.sync_heights(lay_w, &live_b, sheet, gs);
            // All its lines, for a click finds its cell among them, and no
            // picture: one can be taller than the view.
            let live_lb = self.lay_tail(&live_b, lay_w, sheet, gs, View::Text);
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
        let live_b = (!live_lb.keeps(0, live_lb.height)).then_some(live_b);
        Flow { width: lay_w, live: live_lb, live_b, prov, total, tail_gap, height: content_h }
    }

    /// Where a row is in the flow: its top and its height. None for one that shows
    /// nothing.
    fn span_of(&self, m: &Mark, flow: &Flow, sheet: &Sheet, gs: &mut GlyphSource) -> Option<(i32, i32)> {
        if m.block == GRID_KEY {
            let sp = live_row_spans(&flow.live, &flow.prov, m.item, self.grid.dims().0);
            let (&(y0, _), &(y1, h1)) = (sp.first()?, sp.last()?);
            return Some((flow.total + flow.tail_gap + y0, (y1 + h1) - y0));
        }
        let (rel, _, b, at) = self.block_where(sheet, |key, _| key == m.block)?;
        let lb = self.lay_at(b, at, flow.width, sheet, gs, View::NONE, Some((m.item, m.row)));
        let (ly, lh) = lb.row.unwrap_or((0, at.height.max(1)));
        Some((rel + ly, lh))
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
            Place::Row { nth, cut } if cut == self.scrollback.rewraps() && cut % 2 == 0 => {
                // One that left the grid and is held as half of a line goes on
                // in the first row.
                let g = nth.saturating_sub(self.scrollback.first_row());
                let g = usize::try_from(g).unwrap_or(usize::MAX).min(flow.prov.len().saturating_sub(1));
                let piece = flow.prov.get(g).and_then(|&(item, row, _)| piece_at(&flow.live, item, row, was.col));
                let Some((y, h)) = piece else {
                    return (was.scroll_up, None);
                };
                Some((flow.total + flow.tail_gap + y, h))
            }
            Place::Row { .. } => return (was.scroll_up, None),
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

    /// The wheel took the view from `was` to `scroll_up`, and the cursor of a
    /// Normal-mode selection goes with it: to stay on its row while that is in
    /// view, or fills it, and else to go to the next one towards the view that
    /// is. By a count of rows it would pull the view over a row that is higher
    /// than the wheel's step. Where the next one is more than a view away, the
    /// view first goes to the end of the last row before it: one that is about as
    /// high as the view is not wholly in it on either side of a step. The rows of
    /// the screen below its text are not in the picture, and it goes to none.
    ///
    /// The step counts from where a frame would have the view without it: rows may
    /// have landed since the last one, and the end is further away then. A view that
    /// the wheel took to the end is at the end.
    ///
    /// A block is laid once here for all its rows, and none that is out of view
    /// but those of the row that the cursor leaves and of the one it goes to.
    #[allow(clippy::too_many_arguments)]
    pub fn follow(
        &mut self,
        w: usize,
        h: usize,
        gs: &mut GlyphSource,
        sheet: &Sheet,
        was: i32,
        scroll_up: &mut i32,
        rows: &crate::select::Rows,
        cursor: usize,
        run: Option<Mark>,
    ) -> Option<usize> {
        use core::cmp::Ordering;
        let step = scroll_up.saturating_sub(was);
        if step == 0 || rows.is_empty() || !self.holds_normal_frame() {
            return None;
        }
        // The last frame's tail: this one takes its room, as the paint's will.
        self.live_laid = None;
        let (top, ended) = self.ends(sheet, gs);
        let viewh = h as i32 - top;
        let flow = self.flow(w, viewh, ended.map_or(0, |(_, lh)| lh), sheet, gs);
        let most = (flow.height - viewh).max(0);
        let mut was = was;
        let mut seen = Seen { flow: &flow, laid: BTreeMap::new() };
        if let Some(mut held) = self.held {
            let (now, laid) = self.held_at(&held, &flow, viewh, View::Places, sheet, gs);
            // It is often the cursor's block too.
            seen.laid.extend(laid);
            was = now.saturating_add(was.saturating_sub(held.scroll_up));
            // The paint counts on from here.
            held.scroll_up = now;
            self.held = Some(held);
        }
        let was_on = cursor.min(rows.len() - 1);
        let last = (rows.hist() + self.shown_rows() - 1).min(rows.len() - 1);
        let cursor = was_on.min(last);
        // What the paint draws the view to: the line of the selected run, or the
        // cursor's row, which can be a listing higher than the view.
        let drawn = run.map(|m| (m.block, m.item, m.row)).or_else(|| self.row_key(rows, was_on));
        let mut place = self.place_of(&mut seen, drawn, None, sheet, gs);
        // The view nearest to one that has a row in it.
        let nearest = |su: i32, (y, h): (i32, i32)| bring_into_view(su, flow.height - y - h, h, viewh);
        was = was.clamp(0, most);
        // As the paint has it (`span_of`): a row of the screen with nothing in the
        // picture draws no view to it.
        if drawn.is_some_and(|(key, item, _)| {
            key != GRID_KEY || !live_row_spans(&flow.live, &flow.prov, item, self.grid.dims().0).is_empty()
        }) {
            was = nearest(was, place).clamp(0, most);
        }
        let su = if *scroll_up > 0 { was.saturating_add(step).clamp(0, most) } else { 0 };
        *scroll_up = su;
        let near = |place: (i32, i32)| nearest(su, place);
        // A run is let go when its line leaves the view. Its row may still be there.
        let gone = run.is_some() && near(place) != su;
        let mut edge = su;
        if gone || run.is_none() {
            place = self.place_in(&mut seen, rows, cursor, None, sheet, gs);
            edge = near(place);
        }
        // Whether the view would have to go up to a row, down to it, or neither.
        let from = edge.cmp(&su);
        // The rows are in the order of their places: the first one, or the last,
        // of which that is not so.
        let (mut out, mut end) = match from {
            Ordering::Equal => {
                self.laid_last += seen.laid.len();
                return gone.then_some(cursor);
            }
            Ordering::Less => (cursor, 0),
            Ordering::Greater => (cursor, last),
        };
        let view = (flow.height - su - viewh, flow.height - su);
        while out.abs_diff(end) > 1 {
            let mid = out.midpoint(end);
            if near(self.place_in(&mut seen, rows, mid, Some(view), sheet, gs)).cmp(&su) == from {
                out = mid;
            } else {
                end = mid;
            }
        }
        let (mut to, mut row) = (near(self.place_in(&mut seen, rows, end, None, sheet, gs)), end);
        let over = |to: i32| to.abs_diff(was) > viewh.max(0) as u32;
        if over(to) && !over(su) {
            let at = near(self.place_in(&mut seen, rows, out, None, sheet, gs));
            // On the way, and not where the view was: else it would stand.
            if was.min(su) < at && at < was.max(su) {
                (to, row) = (at, out);
            }
        }
        self.laid_last += seen.laid.len();
        *scroll_up = to;
        (gone || row != was_on).then_some(row)
    }

    /// A view at the end of the text is held by nothing: a step from there counts
    /// from the end, whatever held the view before it was taken there.
    pub fn let_go(&mut self) {
        self.held = None;
    }

    /// Whether flat row `i` is the last one of text or behind it. A key that takes
    /// the cursor there takes the view to its end, where it follows what is said.
    pub fn at_the_end(&self, rows: &crate::select::Rows, i: usize) -> bool {
        i + 1 >= rows.hist() + self.shown_rows()
    }

    /// The block of flat row `i`, as a frame has it, and the row's place there.
    fn row_key(&self, rows: &crate::select::Rows, i: usize) -> Option<(u64, usize, usize)> {
        let fr = rows.get(&self.scrollback, i)?;
        Some((block_key(&self.scrollback, fr)?, fr.item, fr.row))
    }

    /// Where flat row `i` is in the flow: its top and its height. With `view`,
    /// its block's for a row of one that is out of it: on the same side.
    fn place_in(&self, seen: &mut Seen, rows: &crate::select::Rows, i: usize, view: Option<(i32, i32)>, sheet: &Sheet,
        gs: &mut GlyphSource) -> (i32, i32) {
        self.place_of(seen, self.row_key(rows, i), view, sheet, gs)
    }

    /// The same for a row named by its block and its place there.
    fn place_of(&self, seen: &mut Seen, row: Option<(u64, usize, usize)>, view: Option<(i32, i32)>, sheet: &Sheet,
        gs: &mut GlyphSource) -> (i32, i32) {
        let flow = seen.flow;
        let tail = flow.total + flow.tail_gap;
        let Some((of, item, row)) = row else {
            return (tail, 0);
        };
        if of == GRID_KEY {
            let cols = self.grid.dims().0;
            // A row of the screen behind its text is where that ends.
            let ends = |(y, h): (i32, i32), at: usize| if at == item { (tail + y, h) } else { (tail + y + h, 0) };
            return (0..=item)
                .rev()
                .find_map(|at| {
                    let sp = live_row_spans(&flow.live, &flow.prov, at, cols);
                    let (&(y0, _), &(y1, h1)) = (sp.first()?, sp.last()?);
                    Some(ends((y0, y1 + h1 - y0), at))
                })
                .unwrap_or((tail, 0));
        }
        let Some((rel, key, b, at)) = self.block_where(sheet, |key, _| key == of) else {
            return (tail, 0);
        };
        if view.is_some_and(|(top, end)| rel + at.height <= top || rel >= end) {
            return (rel, at.height);
        }
        let laid = seen.laid.entry(key).or_insert_with(|| self.lay_at(b, at, flow.width, sheet, gs, View::Places, None));
        let (y, h) = laid.place_of(item, row).unwrap_or((0, at.height.max(1)));
        (rel + y, h)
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
    /// the scrollback flows through the proportional `layout_block`/`render_block`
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
    /// `scroll_up` is the view's offset from the bottom, in pixels; a Normal
    /// mode `mark` (the cursor row + its selected obj run) drags it so the
    /// row is visible (Helix: the view follows the cursor), and the clamped
    /// result is written back. The mark paints the row's band and, for a
    /// selected run, the ember underline (the console renderer's pass).
    pub fn render(
        &mut self,
        cart: &mut Cartoon,
        w: usize,
        h: usize,
        gs: &mut GlyphSource,
        sheet: &Sheet,
        scroll_up: &mut i32,
        mark: Option<Mark>,
    ) -> i32 {
        self.render_selected(&mut Canvas::list(cart), w, h, gs, sheet, scroll_up, mark, None)
    }

    /// `render` with a Normal-mode selection: every row of `bands`
    /// (`selection_bands`) is banded as the cursor's row is, each once --
    /// the console renderer's `sel_rows`.
    ///
    /// However long the history, a frame needs memory for what it shows: a
    /// layout keeps the rows in view and lets the others go (`View`), and the
    /// paint goes onto the canvas as it comes. So a session whose account is at
    /// its limit goes on showing its tiles.
    #[allow(clippy::too_many_arguments)]
    pub fn render_selected(
        &mut self,
        to: &mut Canvas<'_>,
        w: usize,
        h: usize,
        gs: &mut GlyphSource,
        sheet: &Sheet,
        scroll_up: &mut i32,
        mark: Option<Mark>,
        bands: Option<&Bands>,
    ) -> i32 {
        let content_h = self.paint_frame(to, w, h, gs, sheet, scroll_up, mark, bands);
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
        mark: Option<Mark>,
        bands: Option<&Bands>,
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
        self.whole = self.pinned && *scroll_up == 0 && mark.is_none();

        let widthi = w as i32;
        let view_end = h as i32;
        let viewh = h as i32 - top;
        let flow = self.flow(w, viewh, ended_line.map_or(0, |(_, lh)| lh), sheet, gs);
        let (lay_w, tail_gap, content_h) = (flow.width, flow.tail_gap, flow.height);
        let live_cols = self.grid.dims().0;

        // A reader in the history stays where they are (HALCYON-INSTRUMENT
        // 7.7): the line they saw first is there again, whatever was said
        // since, however the rows above it are laid now; and what was moved
        // since then is moved from there.
        let held = self.held.take().filter(|_| *scroll_up > 0);
        let its = held.and_then(|was| match was.at {
            Place::Line(l) => self.block_where(sheet, |_, b| b.id == l.block).map(|(rel, key, _, at)| (rel, key, at.height)),
            Place::Row { .. } => None,
        });
        // The mark's row drags the view so that it is visible. In the block that the
        // view is held by one lay says where both are.
        let both = mark.filter(|m| its.is_some_and(|(_, key, _)| key == m.block));
        let mut span = mark.filter(|_| both.is_none()).and_then(|m| {
            let span = self.span_of(&m, &flow, sheet, gs)?;
            self.laid_last += (m.block != GRID_KEY) as usize;
            Some(span)
        });
        let dragged = |su: i32, span: Option<(i32, i32)>| {
            let su = span.map_or(su, |(r, lh)| bring_into_view(su, content_h - r - lh, lh, viewh));
            su.clamp(0, (content_h - viewh).max(0))
        };
        let mut found: Option<(u64, LaidBlock)> = None;
        if let Some(was) = held {
            let moved = scroll_up.saturating_sub(was.scroll_up);
            let view = match (both, its) {
                (Some(m), _) => View::Place(m.item, m.row),
                // The rows that show if only the wheel and the mark move the block.
                (None, Some((rel, ..))) => {
                    let ends = content_h - view_end - rel;
                    let y = dragged(was.y.saturating_add(moved).saturating_add(ends), span).saturating_sub(ends);
                    View::Rows(y.saturating_neg(), view_end.saturating_sub(y))
                }
                (None, None) => View::NONE,
            };
            let (now, laid) = self.held_at(&was, &flow, viewh, view, sheet, gs);
            *scroll_up = now.saturating_add(moved);
            self.laid_last += laid.is_some() as usize;
            found = laid;
            if let (Some(m), Some((rel, _, high)), Some((_, lb))) = (both, its, found.as_mut()) {
                let (y, lh) = lb.place_of(m.item, m.row).unwrap_or((0, high.max(1)));
                span = Some((rel + y, lh));
            }
            // The row it was laid for is not the cursor's, which has a band.
            if let Some((_, lb)) = found.as_mut() {
                lb.row = None;
            }
        }
        *scroll_up = dragged(*scroll_up, span);
        let su = *scroll_up;
        let Flow { live: live_lb, live_b, prov, .. } = flow;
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
            tall: if p.picture { p.h } else { 0 },
            scroll_up: su,
        };
        let mut held: Option<Held> = None;
        let mut frame = core::mem::take(&mut self.frame);
        let (mut blocks_laid, mut lines_laid, mut items_laid) = (0, 0, 0);
        for (key, b, at) in self.stands() {
            frame.push((key, y, at.height));
            if at.height > 0 && y + at.height >= 0 && y <= view_end {
                let m = mark.filter(|m| m.block == key);
                let found = found.take_if(|f| f.0 == key).map(|f| f.1);
                let lb = found.filter(|lb| lb.keeps(-y, view_end - y)).unwrap_or_else(|| {
                    blocks_laid += 1;
                    let view = View::Rows(-y, view_end - y);
                    self.lay_at(b, at, lay_w, sheet, gs, view, m.map(|m| (m.item, m.row)))
                });
                debug_assert_eq!(lb.height, at.height, "a block's height is deterministic");
                if holds && held.is_none() {
                    held = first_piece(&lb, y, top).map(|p| {
                        held_by(p, y, Place::Line(LineAt { block: b.id, item: p.item, row: p.row }))
                    });
                }
                paint_ground(to, &lb, y, gs);
                paint_bands(to.cart, &lb, y, w, sheet, bands, (b, key));
                paint_over(to, &lb, y, gs);
                paint_run(to.cart, &lb, y, sheet, m);
                lines_laid += lb.lines.len();
                items_laid += b.items.len();
            }
            y += at.height;
        }
        self.frame = frame;
        self.laid_last += blocks_laid;
        self.laid_lines_last += lines_laid;
        self.laid_items_last += items_laid;
        y += tail_gap;
        // `y` is now the grid tail's screen-y (== y0 + total + tail_gap). H-4d: the
        // live grid is the virtual trailing block (14.11.5) -- in the frame
        // under GRID_KEY, its marked row banded under the cells, its
        // selected run underlined over them.
        self.frame.push((GRID_KEY, y, live_lb.height));
        let again = live_b
            .as_ref()
            .filter(|_| y <= view_end)
            .map(|b| self.lay_tail(b, lay_w, sheet, gs, View::Rows(-y, view_end - y)));
        self.laid_last += again.is_some() as usize;
        let shown = if live_b.is_none() { Some(&live_lb) } else { again.as_ref() };
        if let Some(lb) = shown {
            paint_ground(to, lb, y, gs);
        }
        if holds && held.is_none() {
            held = first_piece(&live_lb, y, top).and_then(|piece| {
                let g = prov.iter().position(|p| p.0 == piece.item && p.1 == piece.row)?;
                let nth = self.scrollback.first_row().saturating_add(g as u64);
                Some(held_by(piece, y, Place::Row { nth, cut: self.scrollback.rewraps() }))
            });
        }
        self.held = held;
        let gm = mark.filter(|m| m.block == GRID_KEY);
        // The marked grid row's band, proportional (a soft-wrapped row spans
        // several laid lines) -- painted UNDER the cells.
        if let Some(m) = gm {
            for (by, bh) in live_row_spans(&live_lb, &prov, m.item, live_cols) {
                to.cart.ops.push(Op::Rect {
                    x: 0,
                    y: y + by,
                    w: w as u32,
                    h: bh as u32,
                    color: sheet.sel_bg,
                });
            }
        }
        for r in (0..prov.len())
            .filter(|&r| bands.is_some_and(|b| b.has(GRID_KEY, r, usize::MAX)) && gm.is_none_or(|m| m.item != r))
        {
            for (by, bh) in live_row_spans(&live_lb, &prov, r, live_cols) {
                to.cart.ops.push(Op::Rect {
                    x: 0,
                    y: y + by,
                    w: w as u32,
                    h: bh as u32,
                    color: sheet.sel_bg,
                });
            }
        }
        if let Some(lb) = shown {
            paint_over(to, lb, y, gs);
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
        let caret = self.paints_caret(inst) && self.caret_on;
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
        // The selected obj run underlined, proportional -- each laid piece of a
        // wrapped run over its real x-extent, painted OVER the cells.
        if let Some(Mark {
            item,
            obj: Some(key),
            ..
        }) = gm
        {
            if let Some((c0, n, _)) = self.grid_run(item, key) {
                for (by, x0, x1) in live_run_underline(&live_lb, &prov, item, c0, n, sheet.mark_w) {
                    to.cart.ops.push(Op::Rect {
                        x: x0,
                        y: y + by,
                        w: (x1 - x0).max(1) as u32,
                        h: sheet.mark_w as u32,
                        color: sheet.accent,
                    });
                }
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
        // are done being borrowed); `grid_click` / `grid_run_rect` invert through
        // it until the next render replaces it.
        self.live_laid = Some((live_lb, prov, y));
        self.painted = Painted {
            width: lay_w,
            open: self.scrollback.open_block().id,
            left: if self.whole { self.scrollback.rows_left() } else { self.scrollback.first_row() },
            cut: self.scrollback.rewraps(),
        };
        self.note_painted_grid();
        self.whole = false;
        content_h
    }

    /// Drop every cached height: a SHEET change (a display scale change,
    /// HALCYON-SCALE 6) re-sizes every block at the same width, which the
    /// width key alone cannot see.
    pub fn invalidate_heights(&mut self) {
        self.heights.clear();
        self.heights_width = 0;
    }

    /// Bring the cache in line with the scrollback at `width`, the live screen
    /// `live` behind it: a width change invalidates everything; blocks evicted
    /// at the front drop off, and what is left stays as it was laid; a block is
    /// laid ONCE for its height and dropped, and again only when something it
    /// depends on has changed. Returns the number of blocks laid out.
    fn sync_heights(&mut self, width: i32, live: &Block, sheet: &Sheet, gs: &mut GlyphSource) -> usize {
        if self.heights_width != width {
            self.heights.clear();
            self.heights_width = width;
        }
        let media = Some(&self.media);
        let (frozen, open) = (self.scrollback.frozen_blocks(), self.scrollback.open_block());
        let block = |i: usize| frozen.get(i).unwrap_or(open);
        while self.heights.front().is_some_and(|at| at.id < block(0).id) {
            self.heights.pop_front();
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
            let same = was.is_some_and(|at| at.rev == b.rev && at.badge == badge(b) && at.from == from);
            let next = [shows, says].map(|j| (j < n).then(|| (block(j).id, block(j).rev)));
            let lead = match was {
                _ if badge(b).is_some() => Lead::default(),
                Some(at) if same && at.next == next && says < n => at.lead.clone(),
                _ => {
                    let empty = (shows < says).then(|| Lead::rows(block(shows)).next()).flatten();
                    let said = if says < n { Some(block(says)) } else { Some(live).filter(|_| !self.pinned) };
                    let rows = empty.into_iter().chain(said.into_iter().flat_map(Lead::rows));
                    Lead::of(b, rows.inspect(|_| walked += 1), sheet, gs, media)
                }
            };
            if same && was.is_some_and(|at| at.lead == lead) {
                self.heights[i].next = next;
            } else {
                let empty = b.items.iter().all(blank_line);
                let (lb, to) = lay(b, width, sheet, gs, media, &from, &lead, badge(b), View::NONE, None);
                laid += usize::from(!b.items.is_empty());
                items += b.items.len();
                let at = Stand { id: b.id, rev: b.rev, items: b.items.len() as u32, badge: badge(b), empty, from, lead, next, height: lb.height, to };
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

/// H-4d: the frame / `Mark` key of the live grid, the virtual trailing block
/// (`Mark.item` is then the grid row, `Mark.obj` a `grid_runs` key).
pub const GRID_KEY: u64 = u64::MAX - 1;

/// H-4d: a Normal-mode cursor position in a tile's transcript, as `render`
/// paints it: the block (id, u64::MAX for the open block, or GRID_KEY), the
/// row (an item, and a table row when the item is a table; the grid row
/// under GRID_KEY), and the selected obj run on it, if any. With a run selected
/// in a `pre`, the row is the line that has it (`menu::run_line`).
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct Mark {
    pub block: u64,
    pub item: usize,
    pub row: usize,
    pub obj: Option<u16>,
}

/// The rows of a Normal-mode selection, from the first to the last, each keyed
/// as a `Mark` keys the cursor, but a `pre` always as the one row it is. The
/// rows between are not listed: a frame asks for the ones it shows.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct Bands {
    lo: (u64, usize, usize),
    hi: (u64, usize, usize),
}

impl Bands {
    /// A row's place in the order the blocks are shown in: the frozen ones by
    /// their ids, the open one, the live grid.
    fn place(block: u64, item: usize, row: usize) -> (u64, usize, usize) {
        let block = match block {
            GRID_KEY => u64::MAX,
            u64::MAX => u64::MAX - 1,
            id => id,
        };
        (block, item, row)
    }

    /// Whether the row is one of them.
    pub fn has(&self, block: u64, item: usize, row: usize) -> bool {
        (self.lo..=self.hi).contains(&Self::place(block, item, row))
    }
}

/// The block key `render` matches a flat row against: a frozen block's id,
/// `u64::MAX` for the open block, `GRID_KEY` for a live-grid row; none for a
/// frozen block that is gone.
pub fn block_key(t: &Transcript, fr: crate::select::FlatRow) -> Option<u64> {
    if fr.block == crate::select::GRID_BLOCK {
        Some(GRID_KEY)
    } else if fr.block == usize::MAX {
        Some(u64::MAX)
    } else {
        t.frozen_blocks().get(fr.block).map(|b| b.id)
    }
}

/// `scroll_up`, moved no further than it takes to bring a row into a view of
/// `viewh`: the row is `h` high and ends `from_bottom` above the content's end.
/// One that is higher than the view fills it, and the view moves freely in it.
pub fn bring_into_view(scroll_up: i32, from_bottom: i32, h: i32, viewh: i32) -> i32 {
    let top = from_bottom.saturating_add(h).saturating_sub(viewh);
    scroll_up.clamp(from_bottom.min(top), from_bottom.max(top))
}

/// The cursor of a selection as `render_selected` marks it; none for a row that
/// is gone. With a run selected in a `pre`, the row is the line that has it.
pub fn selection_mark(t: &Transcript, flat: &crate::select::Rows, sel: &crate::select::Sel) -> Option<Mark> {
    let fr = flat.get(t, sel.cursor)?;
    let fr = sel.obj.map_or(fr, |o| crate::menu::run_line(t, fr, o));
    Some(Mark { block: block_key(t, fr)?, item: fr.item, row: fr.row, obj: sel.obj })
}

/// The rows of an anchored selection as `render_selected` bands them; none
/// without an anchor, where the cursor's row is the `Mark`'s to band.
pub fn selection_bands(t: &Transcript, flat: &crate::select::Rows, sel: &crate::select::Sel) -> Option<Bands> {
    sel.anchor?;
    let (lo, hi) = sel.range();
    let place = |i: usize| {
        let fr = flat.get(t, i)?;
        Some(Bands::place(block_key(t, fr)?, fr.item, fr.row))
    };
    Some(Bands { lo: place(lo)?, hi: place(hi.min(flat.len().checked_sub(1)?))? })
}

/// The cursor row's band (`sel_bg`, full width), over the block's grounds and
/// under its text: the row the layout was asked to place, when the cursor is
/// in this block.
fn paint_mark(cart: &mut Cartoon, lb: &LaidBlock, y: i32, w: usize, sheet: &Sheet) {
    if let Some((ly, lh)) = lb.row {
        cart.ops.push(Op::Rect {
            x: 0,
            y: y + ly,
            w: w as u32,
            h: lh.max(0) as u32,
            color: sheet.sel_bg,
        });
    }
}

/// The rows of `bands` in the block `b`, `key`, that the layout kept, a picture
/// is one, banded as `paint_mark` bands the cursor's row; that one is among them, and without
/// `bands` it is the only one.
fn paint_bands(
    cart: &mut Cartoon,
    lb: &LaidBlock,
    y: i32,
    w: usize,
    sheet: &Sheet,
    bands: Option<&Bands>,
    (b, key): (&Block, u64),
) {
    let Some(bands) = bands else { return paint_mark(cart, lb, y, w, sheet) };
    let mut band = |top: i32, h: i32| cart.ops.push(Op::Rect { x: 0, y: y + top, w: w as u32, h: h.max(0) as u32, color: sheet.sel_bg });
    // The row a line belongs to: only a table's rows are told apart.
    let row_of = |l: &LaidLine| match b.items.get(l.src_item) {
        Some(Item::Table(_)) => (l.src_item, l.src_row),
        _ => (l.src_item, usize::MAX),
    };
    let mut lines = lb.lines.iter().filter(|l| l.src_item != usize::MAX).peekable();
    while let Some(first) = lines.next() {
        let (item, row) = row_of(first);
        let mut end = first.y + first.h;
        while let Some(l) = lines.next_if(|l| row_of(l) == (item, row)) {
            end = l.y + l.h;
        }
        if bands.has(key, item, row) {
            band(first.y, end - first.y);
        }
    }
    for p in lb.pictures.iter().filter(|p| bands.has(key, p.item, p.row)) {
        band(p.y, p.h);
    }
}

/// The selected run's ember underline (the sheet's 2-px mark) over the text.
fn paint_run(cart: &mut Cartoon, lb: &LaidBlock, y: i32, sheet: &Sheet, m: Option<Mark>) {
    if let Some(Mark {
        item,
        row,
        obj: Some(obj),
        ..
    }) = m
    {
        if let Some(r) = run_rect(lb, item, row, obj) {
            cart.ops.push(Op::Rect {
                x: r.0,
                y: y + r.1 + r.3 - sheet.mark_w,
                w: r.2.max(1) as u32,
                h: sheet.mark_w as u32,
                color: sheet.accent,
            });
        }
    }
}

/// Paint the live grid's cells at screen origin `(x0, y0)` (a mono
/// cell store: per-cell bg rect when it differs from the ground, then the glyph,
/// then the underline; the block cursor beam last). Out-of-range is impossible
/// -- `Grid::row` and `Grid::cursor` are already clamped (grid.rs), the tile
/// trust boundary (14.11.12).
/// PL-4: the x of column `col` within ONE laid line (line-scoped, for the
/// per-line banding + underline geometry). Past the line's content -> its end.
fn line_col_x(line: &LaidLine, col: usize) -> i32 {
    line.x_of(col).unwrap_or_else(|| line.segs.last().map_or(0, |s| s.x_end))
}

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

/// PL-4: the (block-relative y, h) spans of `live`'s laid lines that have grid
/// row `r`'s columns, also right of the tile. A soft-wrapped row can span several laid lines; a laid
/// line shared by two grid rows bands for both (matching the mono full-row
/// band), and so does a picture. What of a line has left the screen is the
/// screen's first row's: no other row has it. Empty for a row past `prov`.
fn live_row_spans(
    live: &LaidBlock,
    prov: &[(usize, usize, usize)],
    r: usize,
    cols: usize,
) -> Vec<(i32, i32)> {
    let Some(&(item, row, start)) = prov.get(r) else {
        return Vec::new();
    };
    let end = start + cols;
    let start = if r == 0 { 0 } else { start };
    let mut spans = Vec::new();
    for line in live.lines.iter() {
        if line.src_item != item || line.src_row != row {
            continue;
        }
        let shown = line.cols();
        // A row with nothing in it has its line all the same.
        if shown.start < end && shown.end > start || shown.is_empty() && shown.start == start {
            spans.push((line.y, line.h));
        }
    }
    spans.extend(live.pictures.iter().filter(|p| p.item == item && p.row == row).map(|p| (p.y, p.h)));
    spans
}

/// PL-4: the (block-relative line-bottom y, x0, x1) underline segments for grid
/// row `r`'s obj run at grid columns [rc0, rc0+n) -- one per laid line the run
/// crosses, so a wrapped run underlines each piece over its real x-extent.
fn live_run_underline(
    live: &LaidBlock,
    prov: &[(usize, usize, usize)],
    r: usize,
    rc0: usize,
    n: usize,
    mark_w: i32,
) -> Vec<(i32, i32, i32)> {
    let Some(&(item, row, start)) = prov.get(r) else {
        return Vec::new();
    };
    let c0 = start + rc0;
    let c1 = c0 + n;
    let mut out = Vec::new();
    for line in live.lines.iter() {
        if line.src_item != item || line.src_row != row {
            continue;
        }
        let shown = line.cols();
        let a = c0.max(shown.start);
        let b = c1.min(shown.end);
        if a >= b {
            continue;
        }
        out.push((line.y + line.h - mark_w, line_col_x(line, a), line_col_x(line, b)));
    }
    out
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
    use crate::layout::{laid_line_for, layout_block, layout_block_media};
    use crate::select::Rows;
    use crate::transcript::{Item, OPEN_BLOCK_MAX_COST};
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
        assert_eq!(t.scrollback.max_cost(), had, "a new share gives it no more");
        feed(&mut t, 4000);
        assert!(t.scrollback.stored_cost() <= had + OPEN_BLOCK_MAX_COST, "it grew to {}", t.scrollback.stored_cost());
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
        let content = t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0, None);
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
        let grid_only = t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0, None);
        // Three lines scroll off -> the scrollback grows -> the content is taller
        // than the grid tail alone (the flow renders above it, 14.11.3).
        t.apply(scrolled(&t, vec![false, false, false], vec![vec![cell('a')], vec![cell('b')], vec![cell('c')]]));
        assert_eq!(t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0, None), grid_only, "three of its rows have moved, and x is under them");
        t.apply(unchanged(&t));
        let with_hist = t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0, None);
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
        t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0, None);
        let flowing = tail_y(&t);
        assert!(
            flowing > sheet.pad_top,
            "premise: unpinned, the history pushes the tail down the view ({flowing})"
        );

        t.apply(Record::Control(Control::ScreenErased));
        let content = t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0, None);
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
        t.render(&mut cart, w, h, &mut gs, &sheet, &mut up, None);
        assert_eq!(
            up,
            content - h as i32,
            "and all of it is reachable by scrolling up"
        );

        t.apply(scrolled(&t, vec![false], vec![vec![cell('z')]]));
        t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0, None);
        assert_eq!(tail_y(&t), sheet.pad_top, "until the repaint the page stands");
        t.apply(unchanged(&t));
        t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0, None);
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
        let content = t.render(&mut cart, w, h, &mut gs, &s, &mut 0, None);
        assert!(content < h as i32 && !t.lane, "premise: it fits unpinned");
        t.apply(Record::Control(Control::ScreenErased));
        let mut cart = Cartoon::new();
        let content = t.render(&mut cart, w, h, &mut gs, &s, &mut 0, None);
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
        t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0, None);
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
        let fresh = t.render(&mut cart, w, h, &mut gs, &s, &mut 0, None);
        let fresh_y = t.live_laid.as_ref().map(|l| l.2);
        t.apply(Record::Control(Control::ScreenErased));
        let mut cart = Cartoon::new();
        let pinned = t.render(&mut cart, w, h, &mut gs, &s, &mut 0, None);
        assert_eq!(
            (pinned, t.live_laid.as_ref().map(|l| l.2), t.lane),
            (fresh, fresh_y, false),
            "nothing to scroll to, so nothing moves"
        );
    }

    /// Scrolled up into the history of a pinned tile, a mark on the tail's row
    /// drags the view down until that row is inside it.
    #[test]
    fn a_mark_on_the_pinned_tail_drags_the_view_to_it() {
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
        t.render(&mut cart, w, h, &mut gs, &sheet, &mut su, None);
        assert!(su > 0, "premise: scrolled up into the history");
        let mark = Mark {
            block: GRID_KEY,
            item: 0,
            row: usize::MAX,
            obj: None,
        };
        let mut cart = Cartoon::new();
        t.render(&mut cart, w, h, &mut gs, &sheet, &mut su, Some(mark));
        let band = cart
            .ops
            .iter()
            .find_map(|o| match o {
                Op::Rect {
                    y, h: bh, color, ..
                } if *color == sheet.sel_bg => Some((*y, *bh as i32)),
                _ => None,
            })
            .expect("the marked row paints its band");
        assert!(
            band.0 >= 0 && band.0 + band.1 <= h as i32,
            "the marked row is in view: {band:?} of {h}"
        );
    }

    /// A Normal-mode selection bands each row it covers -- the console
    /// renderer's `sel_rows` -- through the history and into the live grid;
    /// without an anchor only the cursor's row is banded.
    #[test]
    fn a_selection_bands_each_row_it_covers() {
        let mut gs = GlyphSource::new_vendored(512);
        let sheet = crate::layout::daylight_sheet(100);
        let (cw, ch, _) = gs.mono_cell();
        let (w, h) = ((20 * cw) as usize, (60 * ch) as usize);
        let mut t = history_tile(20, 4, 1000);
        push_history(&mut t, 4, 3, 'm');
        t.apply(Record::CellDiff {
            changed: vec![(0, 0, cell('s')), (1, 0, cell('t'))],
            cursor: (1, 1, true),
            wrapped: vec![],
            top_continues: false,
        });
        let flat = crate::select::Rows::of(&t.scrollback, 4);
        let grid0 = flat.hist();
        assert!(
            grid0 >= 4,
            "premise: four history rows precede the grid ({grid0})"
        );
        let banded = |cart: &Cartoon| {
            cart.ops
                .iter()
                .filter(|o| matches!(o, Op::Rect { color, .. } if *color == sheet.sel_bg))
                .count()
        };
        // In the history: rows 1..=3, the cursor on row 3.
        let mut sel = crate::select::Sel::at(3, crate::select::Stamp::default());
        sel.anchor = Some(1);
        let bands = selection_bands(&t.scrollback, &flat, &sel);
        let fr = flat.get(&t.scrollback, 3).unwrap();
        let mark = Mark {
            block: block_key(&t.scrollback, fr).unwrap(),
            item: fr.item,
            row: fr.row,
            obj: None,
        };
        let mut cart = Cartoon::new();
        t.render_selected(&mut Canvas::list(&mut cart), w, h, &mut gs, &sheet, &mut 0, Some(mark), bands.as_ref());
        assert_eq!(
            banded(&cart),
            3,
            "each selected row is banded once, the cursor's included"
        );
        // Across into the grid: the last history row and the grid's first two.
        sel.cursor = grid0 + 1;
        sel.anchor = Some(grid0 - 1);
        let bands = selection_bands(&t.scrollback, &flat, &sel);
        let mark = Mark {
            block: GRID_KEY,
            item: 1,
            row: usize::MAX,
            obj: None,
        };
        let mut cart = Cartoon::new();
        t.render_selected(&mut Canvas::list(&mut cart), w, h, &mut gs, &sheet, &mut 0, Some(mark), bands.as_ref());
        assert_eq!(banded(&cart), 3, "a history row and two grid rows");
        // The control, one variable away: no anchor, the cursor's row alone.
        sel.anchor = None;
        assert_eq!(selection_bands(&t.scrollback, &flat, &sel), None);
        let mut cart = Cartoon::new();
        t.render_selected(&mut Canvas::list(&mut cart), w, h, &mut gs, &sheet, &mut 0, Some(mark), None);
        assert_eq!(banded(&cart), 1);
    }

    /// With an object of a `pre` selected, the line it is on is what the frame marks: banded,
    /// underlined and in view, however long the `pre` is. An anchored selection bands the whole
    /// `pre`, once, and the line is still what the view follows.
    #[test]
    fn a_run_in_a_pre_marks_the_line_it_is_on() {
        let mut gs = GlyphSource::new_vendored(512);
        let sheet = crate::layout::daylight_sheet(100);
        let mut t = daylight_tile(40, 4);
        let text = |s: &str, span: u32| -> Vec<Cell> { s.chars().map(|c| Cell { span, ..cell(c) }).collect() };
        t.apply(osc(1, "zone;k=output"));
        t.apply(osc(2, "pre"));
        let mut rows = Vec::new();
        for i in 0..60u32 {
            t.apply(osc(3 + 2 * i, &alloc::format!("obj;type=path;ref=/n/{i}")));
            t.apply(osc(4 + 2 * i, "/obj"));
            rows.push([text("| ", 2 + 2 * i), text(&alloc::format!("name{i}"), 3 + 2 * i)].concat());
        }
        t.apply(scrolled(&t, vec![false; rows.len()], rows));
        let flat = crate::select::Rows::of(&t.scrollback, 4);
        let at = |i: usize| flat.get(&t.scrollback, i).unwrap();
        let block = |b: usize| if b == usize::MAX { t.scrollback.open_block() } else { &t.scrollback.frozen_blocks()[b] };
        let pre = (0..flat.hist()).find(|&i| matches!(&block(at(i).block).items[at(i).item], Item::Pre(l) if l.len() == 60));
        let pre = pre.expect("premise: the lines are one `pre`, one row");
        let fr = at(pre);
        let runs = crate::menu::runs_on_row(&t.scrollback, fr);
        assert_eq!(runs.len(), 60, "premise: an object on each line");
        let (w, h) = (400usize, 200usize);
        let laid = crate::layout::layout_block(block(fr.block), w as i32, &sheet, &mut gs);
        let line = |n: usize| laid.lines.iter().find(|l| (l.src_item, l.src_row) == (fr.item, n)).map(|l| (l.y, l.h)).unwrap();
        assert!(laid.height > 3 * h as i32, "premise: the `pre` is longer than the view");
        let mut sel = crate::select::Sel::at(pre, crate::select::Stamp::default());
        for (n, up, anchor) in [(0, 0, None), (30, 0, None), (30, i32::MAX / 2, None), (59, i32::MAX / 2, None), (30, 0, Some(pre))] {
            (sel.obj, sel.anchor) = (Some(runs[n]), anchor);
            let mark = selection_mark(&t.scrollback, &flat, &sel);
            let bands = selection_bands(&t.scrollback, &flat, &sel);
            let (mut cart, mut up) = (Cartoon::new(), up);
            t.render_selected(&mut Canvas::list(&mut cart), w, h, &mut gs, &sheet, &mut up, mark, bands.as_ref());
            let rects = |of: u32| {
                let one = move |o: &Op| match *o {
                    Op::Rect { x, y, h, color, .. } if color == of => Some((x, y, h as i32)),
                    _ => None,
                };
                cart.ops.iter().filter_map(one).collect::<Vec<_>>()
            };
            let key = block_key(&t.scrollback, fr).unwrap();
            let top = t.frame.iter().find(|f| f.0 == key).unwrap().1;
            let (y, lh) = (top + line(n).0, line(n).1);
            assert!(y >= 0 && y + lh <= h as i32, "line {n} is in view: {y} + {lh} of {h}");
            let band = rects(sheet.sel_bg);
            assert_eq!(band.len(), 1, "one band, painted once: {band:?}");
            if anchor.is_none() {
                assert_eq!(band[0], (0, y, lh), "the line alone");
            } else {
                assert!(band[0].1 <= 0 && band[0].1 + band[0].2 >= h as i32, "all of the `pre` in view: {band:?}");
            }
            let under: Vec<_> = rects(sheet.accent).into_iter().filter(|r| r.2 == sheet.mark_w).collect();
            assert_eq!(under.len(), 1, "one underline: {under:?}");
            assert_eq!(under[0].1, y + lh - sheet.mark_w, "under the line's own object");
        }
    }

    /// The cursor's band is seen from edge to edge, whatever the row's own ground: beside the text
    /// there is no other colour, and the text is on it.
    #[test]
    fn a_band_shows_on_the_ground_of_every_row() {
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
                let flat = crate::select::Rows::of(&t.scrollback, 4);
                let row = if kind == "grid" { flat.hist() + 1 } else { 0 };
                let sel = crate::select::Sel::at(row, crate::select::Stamp::default());
                let mark = selection_mark(&t.scrollback, &flat, &sel);
                let (w, h) = (600usize, 300usize);
                let mut draw = |mark: Option<Mark>| {
                    let (mut cart, mut px) = (Cartoon::new(), vec![0u32; w * h]);
                    t.render_selected(&mut Canvas::list(&mut cart), w, h, &mut gs, &sheet, &mut 0, mark, None);
                    let band = cart.ops.iter().find_map(|o| match *o {
                        Op::Rect { y, h, color, .. } if color == sheet.sel_bg => Some((y as usize, h as usize)),
                        _ => None,
                    });
                    cartoon::execute(&cart, &gs.packer.store, &cart.blobs, &mut px, w, None);
                    (px, band)
                };
                let what = alloc::format!("{kind} under {:?}", sheet.flow);
                let (plain, none) = draw(None);
                assert_eq!(none, None, "premise: no band without a cursor ({what})");
                let (px, band) = draw(mark);
                let (y, lh) = band.unwrap_or_else(|| panic!("no band ({what})"));
                let (middle, whole) = ((y + lh / 2) * w, y * w..(y + lh) * w);
                assert_eq!((px[middle], px[middle + w / 2]), (sheet.sel_bg, sheet.sel_bg), "{what}");
                assert_ne!(plain[middle + w / 2], sheet.sel_bg, "premise: another ground without it ({what})");
                let of_the_band = px[whole.clone()].iter().filter(|&&p| p == sheet.sel_bg).count();
                assert!((lh * w * 9 / 10..lh * w).contains(&of_the_band), "{of_the_band} of {} ({what})", lh * w);
                assert!(px[..whole.start] == plain[..whole.start] && px[whole.end..] == plain[whole.end..], "that row alone ({what})");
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
                        for it in &b.items {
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
        let content = t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0, None);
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
            whole: false,
            resize_acked: false,
            screen_pending: false,
            heights: VecDeque::new(),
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
            t.render(&mut cart, w, h, &mut gs, &sheet, su, None);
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
        t.render(&mut cart, w, h, &mut gs, &sheet, &mut su, None);
        let was = (t.frame[0], su);
        say(&mut t, 7);
        t.render(&mut cart, w, h, &mut gs, &sheet, &mut su, None);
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
                t.render(&mut cart, w, h, &mut gs, &sheet, &mut su, None);
                su = step * 17;
                t.render(&mut cart, w, h, &mut gs, &sheet, &mut su, None);
                let first = |t: &Tile, gs: &mut GlyphSource| pieces_seen(t, (w, h), &sheet, gs).swap_remove(0);
                let was = first(&t, &mut gs);
                match t.held.unwrap().at {
                    Place::Row { .. } => from_screen += 1,
                    Place::Line(_) => from_history += 1,
                }
                in_a_line += (was.2 > 0) as i32;
                let before = su;
                for (k, line) in last[at..].split_inclusive('\n').enumerate() {
                    seam_step(&mut t, &mut p, &mut v, line.as_bytes());
                    t.render(&mut cart, w, h, &mut gs, &sheet, &mut su, None);
                    assert_eq!(first(&t, &mut gs), was, "profile {n}, {step} steps up, line {k}");
                }
                assert!(su > before + 40 * 14, "premise: much was said below");
            }
            assert!(from_screen > 2 && from_history > 2 && in_a_line > 2, "premise: {from_screen} {from_history} {in_a_line}");
        }
    }

    /// The cursor's row is in view and has its band, also when it is a
    /// picture, in the history and on the live screen: all of it if it fits,
    /// the nearer end if it does not, and where the view was if that is inside
    /// it. An anchored selection bands the pictures in it.
    #[test]
    fn a_picture_is_a_row_that_the_cursor_can_stand_on() {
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
                let flat = Rows::of(&t.scrollback, t.grid.content_rows());
                let on_grid = |i: usize| t.grid.row(i).iter().map(|c| c.ch).collect::<String>();
                let row = (0..flat.len())
                    .find(|&i| match flat.get(&t.scrollback, i).unwrap() {
                        fr if fr.block == crate::select::GRID_BLOCK => on_grid(fr.item).trim() == "caption",
                        fr => crate::select::row_text(&t.scrollback, fr).trim() == "caption",
                    })
                    .expect("the picture's row");
                assert_eq!(flat.get(&t.scrollback, row).unwrap().block == crate::select::GRID_BLOCK, behind == 2, "premise: {at}");
                let mut sel = crate::select::Sel::at(row, crate::select::Stamp::of(&t.scrollback, &flat));
                for anchor in [None, Some(row - 2)] {
                    sel.anchor = anchor;
                    let mut su = from;
                    let mut cart = Cartoon::new();
                    let (mark, bands) = (selection_mark(&t.scrollback, &flat, &sel), selection_bands(&t.scrollback, &flat, &sel));
                    t.render_selected(&mut Canvas::list(&mut cart), w, h, &mut gs, sheet, &mut su, mark, bands.as_ref());
                    let flow = whole_flow(&t, t.painted.width, sheet, &mut gs);
                    let (y, high) = (flow.iter().zip(t.frame.iter()))
                        .find_map(|((_, laid), &(_, y, _))| laid.images.first().map(|i| (y + i.y, laid.image_size(i).1 as i32)))
                        .expect("the picture");
                    let end = h as i32;
                    let want = if (from > 0) == (high <= end) { y + high == end } else { y == 0 };
                    let want = want || su == from && y >= 0 && y + high <= end;
                    assert!(want, "{at}: the picture is at {y}, {high} high");
                    let band = |o: &&Op| matches!(o, Op::Rect { x: 0, y: by, w: bw, h: bh, color } if (*by, *bw, *bh, *color) == (y, w as u32, high as u32, sheet.sel_bg));
                    assert_eq!(cart.ops.iter().filter(band).count(), 1, "{at}, anchor {anchor:?}: its band");
                    if high > end {
                        let inside = if from > 0 { su - 300 } else { su + 300 };
                        su = inside;
                        t.render_selected(&mut Canvas::list(&mut cart), w, h, &mut gs, sheet, &mut su, mark, bands.as_ref());
                        assert_eq!(su, inside, "{at}: the view moves in the picture");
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
            for it in t.scrollback.frozen_blocks().iter().chain([t.scrollback.open_block()]).flat_map(|b| &b.items) {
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

    /// The wheel in Normal mode shows a reader all there is, up and down: the
    /// view goes on by no less than a step, and every line and picture is in it.
    #[test]
    fn the_wheel_goes_over_nothing_in_normal_mode() {
        for (n, sheet) in both_profiles().iter().flat_map(|s| [s, s]).enumerate() {
            let zones = n % 2 == 1;
            let mut t = tall_things(sheet, zones);
            assert_eq!(t.scrollback.frozen_blocks().len() > 7, zones, "premise: each in a block of its own");
            for [notches, stayed, short, stopped] in wheel_all_over(&mut t, sheet, 200, &alloc::format!("profile {n}")) {
                assert!(notches > 60 && stayed > notches / 2 && short < 4 && stopped == 0, "{notches} {stayed} {short} {stopped}");
            }
        }
    }

    /// The same in a tile that is little higher than the wheel's step, or as high.
    #[test]
    fn the_wheel_goes_over_nothing_in_a_low_tile() {
        for (n, sheet) in both_profiles().iter().flat_map(|s| [s, s]).enumerate() {
            let step = 3 * GlyphSource::new_vendored(1024).mono_cell().1 as usize;
            let mut stops = 0;
            for h in [step, step + 1, step + 7, step + 18] {
                let mut t = view_high_things(sheet, n % 2 == 1, h);
                assert_eq!(t.scrollback.frozen_blocks().len() > 30, n % 2 == 1, "premise: each in a block of its own");
                for [notches, _, _, stopped] in wheel_all_over(&mut t, sheet, h, &alloc::format!("profile {n}, view {h}")) {
                    assert!(notches > 60, "premise: {notches}");
                    stops += stopped;
                }
            }
            assert!(stops > 8, "premise: the view stops at a row that the cursor was not on: {stops}");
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
            t.render(&mut Cartoon::new(), 264, 200, &mut gs, sheet, &mut 0, None);
            let (live, prov) = t.live_block();
            let laid = layout_block(&live, t.painted.width, sheet, &mut gs);
            let tall: i32 = live_row_spans(&laid, &prov, 0, 40).iter().map(|&(_, h)| h).sum();
            assert!(tall > 400, "the first row has the line's beginning: {tall}");
            wheel_all_over(&mut t, sheet, 200, &alloc::format!("profile {n}"));
        }
    }

    /// A tile in Normal mode as the session drives it: what is said, the wheel, a
    /// frame.
    struct Reader {
        t: Tile,
        v: vt::Vt,
        p: kaua_term::Producer,
        flat: Rows,
        seq: u64,
        sel: crate::select::Sel,
        su: i32,
    }

    impl Reader {
        fn new(cols: usize, rows: usize, sheet: &Sheet) -> Reader {
            let mut v = vt::Vt::with_palette(cols, rows, sheet.theme.terminal);
            v.set_capture_events(true);
            let p = kaua_term::Producer::new(&v);
            let t = Tile::new(cols, rows, sheet.theme.terminal);
            let sel = crate::select::Sel::at(0, crate::select::Stamp::default());
            Reader { t, v, p, flat: Rows::default(), seq: u64::MAX, sel, su: 0 }
        }

        fn hears(&mut self, said: &str) {
            seam_step(&mut self.t, &mut self.p, &mut self.v, said.as_bytes());
        }

        fn is_cut(&mut self, cols: usize, rows: usize) {
            self.t.resize_selected(cols, rows, &mut self.flat, &mut self.seq, Some(&mut self.sel));
            for rec in seam_resized(&mut self.p, &mut self.v, cols, rows) {
                self.t.apply(rec);
            }
        }

        fn puts_cursor(&mut self, row: usize) {
            self.seq = u64::MAX;
            self.t.refresh_selected(&mut self.flat, &mut self.seq, None);
            self.sel = crate::select::Sel::at(row.min(self.flat.len() - 1), crate::select::Stamp::of(&self.t.scrollback, &self.flat));
        }

        /// `w` or `b`: the next run that way is selected, if there is one.
        fn next_run(&mut self, forward: bool) -> bool {
            let (t, flat) = (&self.t, &self.flat);
            let runs = |fr: crate::select::FlatRow| match fr.block {
                crate::select::GRID_BLOCK => t.grid_runs(fr.item),
                _ => crate::menu::runs_on_row(&t.scrollback, fr),
            };
            let found = crate::menu::step_run_with(&t.scrollback, flat, self.sel.cursor(), self.sel.run(), forward, runs);
            if let Some((row, obj)) = found {
                self.sel.pick(row, obj);
            }
            found.is_some()
        }

        /// A frame, the wheel having taken the view to `to`. Where the view begins in
        /// the flow, and what is painted.
        fn sees(&mut self, to: i32, (w, h): (usize, usize), gs: &mut GlyphSource, sheet: &Sheet) -> (i32, Vec<u32>) {
            let was = core::mem::replace(&mut self.su, to);
            self.t.refresh_selected(&mut self.flat, &mut self.seq, Some(&mut self.sel));
            if to != was {
                if was == 0 {
                    self.t.let_go();
                }
                let run = selection_mark(&self.t.scrollback, &self.flat, &self.sel).filter(|m| m.obj.is_some());
                if let Some(row) = self.t.follow(w, h, gs, sheet, was, &mut self.su, &self.flat, self.sel.cursor(), run) {
                    self.sel.go(row);
                }
            }
            let mark = selection_mark(&self.t.scrollback, &self.flat, &self.sel);
            let bands = selection_bands(&self.t.scrollback, &self.flat, &self.sel);
            let mut cart = Cartoon::new();
            let there = self.su;
            let content = self.t.render_selected(&mut Canvas::list(&mut cart), w, h, gs, sheet, &mut self.su, mark, bands.as_ref());
            assert!(to == was || self.su == there, "the paint leaves the view where the wheel took it: {} and {there}", self.su);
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
    /// row once, for the view, the cursor, the wheel and a click.
    #[test]
    fn a_row_that_has_left_is_shown_once_before_the_repaint_too() {
        let [mut torn, mut bare, mut high, mut marked, mut picked, mut hits, mut banded] = [0; 7];
        for seed in 1..=9u32 {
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
            let mut both = [Reader::new(40, rows, sheet), Reader::new(40, rows, sheet)];
            let first = String::from("\x1b]1936;v1;zone;k=output\x1b\\") + &random_output(&mut next, 1, 40);
            for r in both.iter_mut() {
                r.hears(&first);
                r.puts_cursor(usize::MAX);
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
                if next(2) == 0 {
                    let near = [rows, 40][next(2) as usize].min(both[0].flat.len());
                    let row = both[0].flat.len() - 1 - next(near as u32) as usize;
                    both.iter_mut().for_each(|r| r.puts_cursor(row));
                    if next(2) == 0 {
                        let forward = next(2) == 0;
                        let found = both[0].next_run(forward);
                        assert_eq!(found, both[1].next_run(forward));
                        picked += i32::from(found);
                    }
                    if next(2) == 0 {
                        let up = 1 + next(4) as i32;
                        for r in both.iter_mut() {
                            r.sel.toggle_anchor();
                            r.sel.mv(-up, r.flat.len());
                        }
                    }
                }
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
                    let [a, b] = &both;
                    let at = alloc::format!("seed {seed}, step {k}, record {n}: {gone} of {rows} rows have left, by {by} to {}, view {h}", a.su);
                    assert_eq!((a.sel.cursor(), a.sel.run(), a.su > 0), (b.sel.cursor(), b.sel.run(), b.su > 0), "{at}");
                    assert_eq!(one.0, two.0, "{at}: where the view begins");
                    let differ = (0..h).find(|&y| one.1[y * w..][..w] != two.1[y * w..][..w]);
                    assert_eq!(differ, None, "{at}: row {differ:?} of the view");
                    for _ in 0..if gone > 0 { 6 } else { 0 } {
                        let (x, y) = (next(120) as i32, next(h as u32) as i32);
                        let [one, two] = [a, b].map(|r| r.t.object_at(x, y, sheet, &mut gs));
                        assert_eq!(one, two, "{at}: a click at {x} {y}");
                        hits += one.is_some() as i32;
                    }
                    if gone > 0 {
                        torn += 1;
                        bare += none as i32;
                        high += (a.su > 0) as i32;
                        marked += (a.sel.cursor() >= a.flat.hist()) as i32;
                        banded += (a.sel.range().1 >= a.flat.hist() && a.sel.range().0 < a.sel.range().1) as i32;
                    }
                }
            }
        }
        assert!(torn > 100 && bare > 10 && high > 30 && marked > 10 && picked > 5 && hits > 5 && banded > 5, "premise: {torn} {bare} {high} {marked} {picked} {hits} {banded}");
    }

    /// The view of a reader stands at every record of what a shell and its programs
    /// say, in Normal mode as well.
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
                let mut r = Reader::new(cols, rows, sheet);
                r.hears(&(z("zone;k=prompt") + "~ > " + &begins("seq 1 90") + &lines(1, 90) + &ends() + &begins("seq 91 130")));
                r.puts_cursor(usize::MAX);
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
                    let mut r = Reader::new(40, 8, sheet);
                    r.hears(&(0..20).map(|i| line(i) + "\r\n").collect::<String>());
                    r.puts_cursor(usize::MAX);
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
                            r.t.resize_selected(cols, rows, &mut r.flat, &mut r.seq, Some(&mut r.sel));
                        }
                        let (sb, live) = (&r.t.scrollback, r.t.live_block().0);
                        let items = sb.frozen_blocks().iter().chain([sb.open_block(), &live]).flat_map(|b| &b.items);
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

    /// A line that goes on when all of the screen has left is a row of the tile until
    /// the repaint: the cursor stays on it, and it is painted with its band.
    #[test]
    fn half_a_line_over_a_bare_screen_is_a_row() {
        for sheet in &both_profiles() {
            let mut gs = GlyphSource::new_vendored(1024);
            for (rows, cells) in [(3usize, 200usize), (3, 230), (5, 400), (8, 900)] {
                let mut both = [Reader::new(40, rows, sheet), Reader::new(40, rows, sheet)];
                for r in both.iter_mut() {
                    r.hears(&(0..12).map(|i| alloc::format!("{i}\r\n")).collect::<String>());
                    r.puts_cursor(usize::MAX);
                    r.sees(0, (264, 200), &mut gs, sheet);
                }
                let [a, b] = &mut both;
                let mut out = Vec::new();
                a.p.feed(&mut a.v, "w".repeat(cells).as_bytes(), &mut out);
                let left = out.swap_remove(0);
                let Record::ScrollOff { rows: gone, wrapped } = &left else { panic!("premise: rows leave first") };
                assert!(gone.len() >= rows && wrapped.last() == Some(&true), "premise: all leave, and the last goes on");
                b.t.apply(left.clone());
                b.t.apply(moved_up(&a.t, gone.len(), true, sheet.theme.terminal));
                a.t.apply(left);
                let [one, two] = [a, b].map(|r| (r.sees(0, (264, 200), &mut gs, sheet), r.sel.cursor(), r.flat.hist()));
                assert_eq!((one.1, one.2, one.0.0), (two.1, two.2, two.0.0), "{rows} rows, {cells} cells");
                assert_eq!(one.1, one.2, "the cursor is on the line that goes on");
                assert!(one.0.1 == two.0.1, "{rows} rows, {cells} cells: the picture");
            }
        }
    }

    /// The row of an end that a new height cuts off: the end starts again at the
    /// caret, wherever that stands on what is left of the screen. On a row that is
    /// still there it stays.
    #[test]
    fn an_end_that_a_new_height_cuts_off_starts_again_at_the_caret() {
        let sheet = &both_profiles()[0];
        for (lines, left) in [(5usize, 0usize), (6, 1), (7, 2), (8, 3)] {
            for on in 0..8 - left {
                let mut r = Reader::new(40, 8, sheet);
                // The caret goes up to row 2, and what is said then takes it down again.
                r.hears(&((0..20).map(|i| alloc::format!("{i}\r\n")).collect::<String>() + "\x1b[5A"));
                let mut out = Vec::new();
                r.p.feed(&mut r.v, "new\r\n".repeat(lines).as_bytes(), &mut out);
                if matches!(out[0], Record::ScrollOff { .. }) {
                    r.t.apply(out.swap_remove(0));
                }
                assert_eq!((r.t.over(), r.t.grid.cursor().0), (left, 2), "premise: rows have left, and the caret is where it was");
                r.puts_cursor(usize::MAX);
                let hist = r.flat.hist();
                r.puts_cursor(hist + on);
                r.t.resize_selected(40, 5, &mut r.flat, &mut r.seq, Some(&mut r.sel));
                let now = if on < 5 - left { on } else { 2usize.saturating_sub(left) };
                assert_eq!((r.sel.cursor(), r.flat.hist()), (hist + now, hist), "{left} rows have left, an end on row {on} of the rest");
            }
        }
    }

    /// A clear made the screen a page of its own, and rows of it have left. A view at
    /// the end shows it as it was painted until the repaint, and a run on it has its
    /// place there. With a cursor on it, it has the rows by which that is named.
    #[test]
    fn a_page_that_rows_have_left_says_where_its_rows_are() {
        let z = |b: &str| alloc::format!("\x1b]1936;v1;{b}\x1b\\");
        let file = |i: usize| z(&alloc::format!("obj;type=path;ref=/f{i}")) + &alloc::format!("file{i}") + &z("/obj") + "\r\n";
        let size = (264usize, 330usize);
        for sheet in &both_profiles() {
            let mut gs = GlyphSource::new_vendored(1024);
            let mut page = |cursor: bool| {
                let mut r = Reader::new(40, 8, sheet);
                r.hears(&(z("zone;k=output") + "old\r\n\x1b[2J\x1b[H" + &(0..7).map(file).collect::<String>()));
                let mut out = Vec::new();
                r.p.feed(&mut r.v, (file(7) + &file(8)).as_bytes(), &mut out);
                let left = out.iter().position(|rec| matches!(rec, Record::ScrollOff { .. })).expect("premise: rows leave");
                out.drain(..=left).for_each(|rec| r.t.apply(rec));
                let over = r.t.over();
                assert!(r.t.pinned && over > 0, "premise: rows have left the page: {over}");
                if cursor {
                    r.puts_cursor(usize::MAX);
                    r.sees(0, size, &mut gs, sheet);
                } else {
                    let mut cart = Cartoon::new();
                    r.t.render_selected(&mut Canvas::list(&mut cart), size.0, size.1, &mut gs, sheet, &mut r.su, None, None);
                }
                r
            };
            let mut r = page(true);
            assert_eq!(r.t.live_laid.as_ref().unwrap().1.len(), r.t.shown_rows(), "the rows that a cursor counts");
            // Esc, and a run of the page: where it says it is, the picture has it.
            r = page(false);
            assert_eq!(r.t.live_laid.as_ref().unwrap().1.len(), 8, "premise: the page as it was");
            r.puts_cursor(usize::MAX);
            assert!(r.next_run(false), "premise");
            let row = r.sel.cursor() - r.flat.hist();
            let key = r.sel.run().unwrap();
            let (x, y, ..) = r.t.grid_run_rect(row, key).expect("it is in the picture");
            let its = r.t.grid_run_obj(row, key).map(|(_, to)| String::from(to));
            let there = r.t.grid_click(x + 2, y + 2).map(|(_, (_, to))| String::from(to));
            assert!(its.is_some() && its == there, "{its:?}, and there is {there:?}");
        }
    }

    /// The rows of the screen below its text are not in the picture. The wheel takes
    /// the view and the cursor where it does on a screen that ends with its text, and
    /// in a view as low as the margin under that too.
    #[test]
    fn the_wheel_goes_to_no_row_behind_the_text() {
        let z = |b: &str| alloc::format!("\x1b]1936;v1;{b}\x1b\\");
        let mut lifted = 0;
        for (n, sheet) in both_profiles().iter().enumerate() {
            let mut gs = GlyphSource::new_vendored(1024);
            let step = 3 * gs.mono_cell().1;
            // An empty row of prose has a line without height, one of plain text has a line.
            for (h, last, prose) in [54usize, 200].into_iter().flat_map(|h| [(h, "", false), (h, "", true), (h, "the last", false), (h, "the last", true)]) {
                let begins = if prose { z("zone;k=output") + &z("em;class=strong") + "it" + &z("/em") } else { String::from("it") };
                let lines = |n: usize| begins.clone() + &(0..n).map(|i| alloc::format!("{i}\r\n")).collect::<String>();
                let mut both = [Reader::new(40, 6, sheet), Reader::new(40, 10, sheet)];
                both[0].hears(&(lines(30) + last));
                both[1].hears(&(lines(34) + "\x1b[4A\x1b[J" + last));
                for r in both.iter_mut() {
                    assert_eq!((r.t.grid.content_rows(), r.t.scrollback.first_row()), (6, 25), "premise: the same text, and rows below it");
                    r.puts_cursor(20);
                    r.sees(0, (264, h), &mut gs, sheet);
                }
                for by in [5, 2, -1, -3, 1, -9, 1, -1, -1, 3, -2, -2, -9] {
                    let [one, two] = both.each_mut().map(|r| r.sees((r.su + by * step).max(0), (264, h), &mut gs, sheet));
                    let [a, b] = &both;
                    let at = alloc::format!("profile {n}, view {h}, last {last:?}, prose {prose}, by {by}");
                    assert_eq!((a.sel.cursor(), a.su), (b.sel.cursor(), b.su), "{at}");
                    assert!(one == two, "{at}: the picture");
                }
                assert!(h > 54 || (28..=30).contains(&both[0].sel.cursor()), "profile {n}: the wheel comes to the last rows: {}", both[0].sel.cursor());
                // A row that is in the picture stays in the view, over the margin.
                let stays = h == 54 && !(prose && last.is_empty());
                assert!(both[0].su == 0 || stays, "profile {n}, last {last:?}: the end is the end: {}", both[0].su);
                lifted += (both[0].su > 0) as i32;
            }
        }
        assert_eq!(lifted, 3, "premise: the margin of one profile is nearly as high as the view");
    }

    /// A line can wrap onto a row with nothing but blanks. The picture has nothing of
    /// that row, and it lies where its line ends: a notch that leaves that in the view
    /// leaves the cursor there.
    #[test]
    fn a_row_with_nothing_of_its_line_lies_where_that_ends() {
        let size = (600usize, 200usize);
        for (n, sheet) in both_profiles().iter().enumerate() {
            let mut gs = GlyphSource::new_vendored(1024);
            let lines = |n: usize| (0..n).map(|i| alloc::format!("{i}\r\n")).collect::<String>();
            let mut r = Reader::new(40, 40, sheet);
            r.hears(&(lines(10) + &"x".repeat(40) + "     \r\n" + &lines(20)));
            r.puts_cursor(10);
            // The frame draws the view to the line, and the wheel takes that off its edge.
            r.sees(0, size, &mut gs, sheet);
            r.sees(r.su + 60, size, &mut gs, sheet);
            assert_eq!(r.sel.cursor(), 10, "premise: the line is in the view");
            r.puts_cursor(11);
            r.sees(r.su, size, &mut gs, sheet);
            let (laid, prov, _) = r.t.live_laid.as_ref().expect("premise: the screen is in the picture");
            assert!(prov[11].2 == 40 && live_row_spans(laid, prov, 11, 40).is_empty(), "premise: blanks alone, of the same line");
            for by in [4, -8, 12, -4, -8, 4] {
                let was = r.su;
                r.sees(was + by, size, &mut gs, sheet);
                assert_eq!((r.sel.cursor(), r.su), (11, was + by), "profile {n}, by {by}");
            }
        }
    }

    /// A step of the wheel is one with a run selected as well. The frame draws the
    /// view to the run's line, and a listing is one row of many lines. The run stays
    /// selected while its line is in view, and holds the view no longer than that.
    #[test]
    fn a_step_with_a_run_selected_is_a_step() {
        let z = |b: &str| alloc::format!("\x1b]1936;v1;{b}\x1b\\");
        let (w, h) = (600usize, 400usize);
        let [mut kept, mut let_go] = [0; 2];
        for (n, sheet) in both_profiles().iter().enumerate() {
            let mut gs = GlyphSource::new_vendored(1024);
            let step = 3 * gs.mono_cell().1;
            for files in [8usize, 100] {
                let file = |i: usize| String::from("| ") + &z(&alloc::format!("obj;type=path;ref=/f{i}")) + &alloc::format!("file{i}") + &z("/obj") + "    |\r\n";
                let lines = |of: &str| (0..80).map(|i| alloc::format!("{of} {i}\r\n")).collect::<String>();
                let listing = z("pre") + "+--------------+\r\n" + &(0..files).map(file).collect::<String>() + "+--------------+\r\n" + &z("/pre");
                let mut r = Reader::new(60, 8, sheet);
                r.hears(&(z("zone;k=output") + &lines("before") + &listing + &lines("behind")));
                for (forward, up, presses) in (0..12).map(|i| (i % 2 == 0, i / 2 % 2 == 0, [1, 2, 5][i / 4])) {
                    r.t.let_go();
                    r.su = 0;
                    // Above the listing for `w`, below it for `b`.
                    r.puts_cursor(if forward { 20 } else { usize::MAX });
                    r.sees(0, (w, h), &mut gs, sheet);
                    for _ in 0..presses {
                        assert!(r.next_run(forward), "premise");
                        r.sees(r.su, (w, h), &mut gs, sheet);
                    }
                    let mut has = r.sel.run();
                    assert!(has.is_some(), "premise");
                    for notch in 0..12 {
                        let was = r.su;
                        r.sees(was + if up { step } else { -step }, (w, h), &mut gs, sheet);
                        let at = alloc::format!("profile {n}, {files} files, forward {forward}, up {up}, {presses} runs on, notch {notch}");
                        assert_eq!(r.su - was, if up { step } else { -step }, "{at}");
                        let run = r.sel.run();
                        assert!(run == has || run.is_none(), "{at}: another run");
                        (kept, let_go) = (kept + run.is_some() as i32, let_go + (has != run) as i32);
                        has = run;
                    }
                }
            }
        }
        assert!(kept > 60 && let_go > 30, "premise: {kept} {let_go}");
    }

    /// A step from the end of the text counts from there, whatever held the view
    /// before a key took it to the end, and whatever landed since.
    #[test]
    fn a_step_from_the_end_counts_from_the_end() {
        let (w, h) = (600usize, 300usize);
        for (n, sheet) in both_profiles().iter().enumerate() {
            let mut gs = GlyphSource::new_vendored(1024);
            let step = 3 * gs.mono_cell().1;
            let lines = |a: usize, b: usize| (a..b).map(|i| alloc::format!("{i} {}\r\n", "word ".repeat(9))).collect::<String>();
            for (lands, cols, forgets) in [(0, 60, false), (40, 60, false), (0, 30, false), (40, 60, true)] {
                let mut r = Reader::new(60, 8, sheet);
                r.hears(&(String::from("\x1b]1936;v1;zone;k=output\x1b\\") + &lines(0, 300)));
                r.puts_cursor(100);
                r.sees(0, (w, h), &mut gs, sheet);
                assert!(r.su > 1000, "premise: the view is far up");
                // `i`, and no frame before the wheel is turned.
                r.su = 0;
                if cols != 60 {
                    r.is_cut(cols, 8);
                }
                if forgets {
                    r.t.forget_history();
                }
                r.hears(&lines(300, 300 + lands));
                r.t.let_go();
                r.su = step;
                let mut cart = Cartoon::new();
                r.t.render(&mut cart, w, h, &mut gs, sheet, &mut r.su, None);
                assert_eq!(r.su, step, "profile {n}, {lands} rows more, {cols} columns, forgotten {forgets}");
            }
        }
    }

    /// The last row of text and every one behind it are the end, where the view
    /// follows what is said; no other row is, nor while the repaint is on its way.
    #[test]
    fn the_end_is_the_last_row_of_text() {
        let sheet = &both_profiles()[0];
        for (more, end) in [("", 3), ("four\r\nfive\r\nsix", 5), ("\r\n\r\n\r\n\r\n\x1b[3A\x1b[J", 2)] {
            let mut r = Reader::new(20, 6, sheet);
            r.hears(&(String::from("one\r\ntwo\r\nthree\r\n") + more));
            r.puts_cursor(0);
            let ends: Vec<bool> = (0..r.flat.len()).map(|i| r.t.at_the_end(&r.flat, i)).collect();
            let hist = r.flat.hist();
            assert_eq!(ends, (0..r.flat.len()).map(|i| i >= hist + end).collect::<Vec<_>>(), "{more:?}, {hist} rows of history");
            // Seven rows more, of which the last has not been painted.
            let mut out = Vec::new();
            r.p.feed(&mut r.v, "x\r\n".repeat(7).as_bytes(), &mut out);
            r.t.apply(out.into_iter().find(|o| matches!(o, Record::ScrollOff { .. })).expect("premise"));
            r.puts_cursor(0);
            // An emptied screen has one empty row, as the repaint will show it.
            let last = r.flat.hist() + r.t.grid.content_rows().saturating_sub(r.t.scrollback.rows_here()).max(1) - 1;
            assert!(r.t.at_the_end(&r.flat, last) && !r.t.at_the_end(&r.flat, last - 1), "{more:?}, before the repaint");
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
                let mut r = Reader::new(40, 8, sheet);
                let lines = |of: &str, n: usize| (0..n).map(|i| alloc::format!("{of} {i}\r\n")).collect::<String>();
                r.hears(&(lines("old", before) + "\x1b[2J\x1b[H" + &lines("new", 3)));
                let look = |t: &mut Tile, gs: &mut GlyphSource| {
                    let (mut cart, mut px, mut su) = (Cartoon::new(), vec![0u32; w * h], 0);
                    t.render(&mut cart, w, h, gs, sheet, &mut su, None);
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

    /// A program that says the same line over and over changes no cell. The rows that
    /// leave are gone from the screen all the same.
    #[test]
    fn a_screen_of_equal_lines_stays_whole() {
        let sheet = &both_profiles()[0];
        let mut gs = GlyphSource::new_vendored(1024);
        let mut r = Reader::new(20, 5, sheet);
        for k in 1..30usize {
            r.hears("y\r\n");
            assert_eq!(r.t.scrollback.rows_here(), 0, "after {k}");
            let text = flow_text(&r.t, sheet, &mut gs);
            assert_eq!(text.iter().filter(|l| l.trim() == "y").count(), k, "{text:?}");
        }
    }

    /// While a program goes on, the view of a reader in Normal mode stands, and a
    /// step of the wheel moves it by a step, whatever is said between two frames.
    /// The cursor goes where it goes when nothing is.
    #[test]
    fn a_step_of_the_wheel_is_one_while_a_program_prints() {
        let (w, h) = (600usize, 400usize);
        for (n, sheet) in both_profiles().iter().enumerate() {
            let mut gs = GlyphSource::new_vendored(1024);
            let step = 3 * gs.mono_cell().1;
            let lines = |a: usize, b: usize| (a..b).map(|i| alloc::format!("{i}\r\n")).collect::<String>();
            for by in [0, step, -step] {
                let mut silent = Vec::new();
                for landing in [0usize, 1, 3, 4, 10, 40] {
                    let mut r = Reader::new(40, 8, sheet);
                    r.hears(&(String::from("\x1b]1936;v1;zone;k=output\x1b\\") + &lines(0, 1500)));
                    r.puts_cursor(700);
                    r.sees(0, (w, h), &mut gs, sheet);
                    // The cursor's row is in the middle of the view, not at its edge.
                    let (top, _) = r.sees(r.su + 4 * step, (w, h), &mut gs, sheet);
                    assert_eq!(r.sel.cursor(), 700, "premise");
                    for k in 0..12 {
                        r.hears(&lines(1500 + k * landing, 1500 + (k + 1) * landing));
                        let (now, _) = r.sees(r.su + by, (w, h), &mut gs, sheet);
                        let at = alloc::format!("profile {n}, {landing} rows a frame, {by} px, frame {k}");
                        assert_eq!(now, top - by * (k as i32 + 1), "{at}");
                        if landing == 0 {
                            silent.push(r.sel.cursor());
                        }
                        assert_eq!(r.sel.cursor(), silent[k], "{at}");
                    }
                }
                assert_eq!(silent[11] == 700, by == 0, "premise: the cursor goes with the wheel: {silent:?}");
            }
        }
    }

    /// What lands and the wheel in one frame are the same as a frame for each: the
    /// view, the cursor, every pixel. Whatever is said, also when the oldest rows
    /// go or all of them, when the grid is cut anew or a picture comes, and
    /// wherever the reader is.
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
            let mut both = [Reader::new(40, rows, sheet), Reader::new(40, rows, sheet)];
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
                r.puts_cursor(usize::MAX);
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
                assert_eq!((one.0, both[0].su, both[0].sel.cursor()), (two.0, both[1].su, both[1].sel.cursor()), "{at}");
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

    /// The wheel moves the view by what it was turned and by nothing else: not to
    /// where the text ends for a cursor behind it, which draws no frame's view
    /// either, and not at all when it was turned back.
    #[test]
    fn a_wheel_that_was_turned_back_moves_nothing() {
        let sheet = &both_profiles()[1];
        let mut gs = GlyphSource::new_vendored(1024);
        let step = 3 * gs.mono_cell().1;
        // So low that the room under the last line fills it.
        let (w, h) = (264usize, sheet.pad_bottom as usize - 8);
        let mut r = Reader::new(40, 8, sheet);
        r.hears(&((0..200).map(|i| alloc::format!("line {i}\r\n")).collect::<String>() + "\x1b[3A\x1b[J"));
        r.puts_cursor(usize::MAX);
        r.sees(0, (w, h), &mut gs, sheet);
        assert_eq!(r.su, 0, "premise: the cursor is on an empty row, and nothing draws the view");
        let last = r.sel.cursor();
        for (cursor, to) in [(last, step), (100, 0)] {
            let mut su = to;
            let row = r.t.follow(w, h, &mut gs, sheet, 0, &mut su, &r.flat, cursor, None).unwrap_or(cursor);
            assert_eq!((row, su), (cursor, to), "from row {cursor} by {to} px, view {h}");
        }
    }

    /// Takes the view of `t`, `h` high, by the wheel to its top and back, and says
    /// of each way: the notches; those that left the cursor on its row; those that
    /// went less than a step; and of these the ones that moved the cursor.
    fn wheel_all_over(t: &mut Tile, sheet: &Sheet, h: usize, of: &str) -> [[i32; 4]; 2] {
        let w = 264usize;
        let mut gs = GlyphSource::new_vendored(1024);
        let mut cart = Cartoon::new();
        let step = 3 * gs.mono_cell().1;
        let flat = Rows::of(&t.scrollback, t.grid.dims().1);
        let mut su = 0;
        let top = t.render(&mut cart, w, h, &mut gs, sheet, &mut su, None) - h as i32;
        assert!(top > 10 * h as i32, "premise: {of}: {top}");
        // The cursor is on the last row that shows anything.
        let mut sel = crate::select::Sel::at(flat.len(), crate::select::Stamp::of(&t.scrollback, &flat));
        while {
            sel.go(sel.cursor() - 1);
            let mark = selection_mark(&t.scrollback, &flat, &sel);
            su = 0;
            t.render(&mut cart, w, h, &mut gs, sheet, &mut su, mark);
            !cart.ops.iter().any(|o| matches!(o, Op::Rect { x: 0, color, .. } if *color == sheet.sel_bg))
        } {}
        [true, false].map(|up| {
            let [mut notches, mut stayed, mut short, mut stopped] = [0; 4];
            // Of the whole flow, from its top: what was in view.
            let mut seen = vec![false; top as usize + h];
            let mut look = |su: i32| seen[(top - su) as usize..][..h].fill(true);
            look(su);
            while su != if up { top } else { 0 } {
                let was = su;
                su += if up { step } else { -step };
                let to = t.follow(w, h, &mut gs, sheet, was, &mut su, &flat, sel.cursor(), None).unwrap_or(sel.cursor());
                let there = su;
                let stays = to == sel.cursor();
                sel.go(to);
                let mark = selection_mark(&t.scrollback, &flat, &sel);
                let content = t.render(&mut cart, w, h, &mut gs, sheet, &mut su, mark);
                assert_eq!(content - h as i32, top, "premise: nothing is said meanwhile");
                let at = alloc::format!("{of}, up {up}, from {was}: {su}, row {to}");
                assert_eq!(there, su, "the paint leaves the view: {at}");
                let gone = if up { su - was } else { was - su };
                if gone == 0 && to == if up { 0 } else { flat.len() - 1 } {
                    // The last row on this way is wholly in view; behind it is nothing but room.
                    break;
                }
                assert!(gone > 0, "the view was pulled back: {at}");
                let whole = gone >= step.min(if up { top - was } else { was });
                look(su);
                let banded = cart.ops.iter().any(|o| matches!(o, Op::Rect { x: 0, y, h: bh, color, .. } if *color == sheet.sel_bg && *y < h as i32 && y + *bh as i32 > 0));
                assert!(banded, "the cursor is in view: {at}");
                notches += 1;
                stayed += stays as i32;
                short += !whole as i32;
                stopped += (!whole && !stays) as i32;
            }
            assert!(notches * step < 3 * top, "the stops take more than two notches of three: {of}, up {up}: {notches} for {top}");
            let flow = whole_flow(t, t.painted.width, sheet, &mut gs);
            let mut pieces = 0;
            for ((_, laid), &(_, y, _)) in flow.iter().zip(t.frame.iter()) {
                let y = y + top - su;
                for (py, ph) in laid.lines.iter().map(|l| (l.y, l.h)).chain(laid.pictures.iter().map(|p| (p.y, p.h))) {
                    let piece = (y + py) as usize..(y + py + ph) as usize;
                    assert!(seen[piece.clone()].iter().all(|&s| s), "{of}, up {up}: {piece:?} was never in view");
                    pieces += 1;
                }
            }
            assert!(pieces > 60, "premise: {of}: {pieces}");
            [notches, stayed, short, stopped]
        })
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

    /// What a notch of the wheel costs in Normal mode, where the cursor has to
    /// be looked for, does not grow with the history: the blocks in view, the
    /// one that the cursor was in, and the live screen.
    #[test]
    fn a_notch_of_the_wheel_lays_what_is_in_view() {
        let z = |b: &str| alloc::format!("\x1b]1936;v1;{b}\x1b\\");
        let (w, h) = (600usize, 300usize);
        for (n, sheet) in both_profiles().iter().enumerate() {
            let mut gs = GlyphSource::new_vendored(1024);
            let mut cart = Cartoon::new();
            let mut v = vt::Vt::with_palette(40, 8, sheet.theme.terminal);
            v.set_capture_events(true);
            let mut p = kaua_term::Producer::new(&v);
            let mut t = Tile::new(40, 8, sheet.theme.terminal);
            let said = (0..20_000).map(|i| alloc::format!("{i}\r\n")).collect::<String>();
            seam_step(&mut t, &mut p, &mut v, (z("zone;k=output") + &said).as_bytes());
            let blocks = t.scrollback.frozen_blocks().len();
            assert!(blocks > 60, "premise: {blocks} blocks");
            let flat = Rows::of(&t.scrollback, t.grid.dims().1);
            let mut su = 0;
            let top = t.render(&mut cart, w, h, &mut gs, sheet, &mut su, None) - h as i32;
            let mut cursor = flat.len() - 3;
            for (k, to) in [400, top / 2, top / 2 + 400, top / 2 - 5000, top, top - 400, 0].into_iter().enumerate() {
                let (was, before) = (su, cursor);
                su = to;
                t.laid_last = 0;
                cursor = t.follow(w, h, &mut gs, sheet, was, &mut su, &flat, cursor, None).unwrap_or(cursor);
                assert!(cursor != before && su.abs_diff(to) <= gs.mono_cell().1 as u32, "premise: profile {n}, step {k}: {before} to {cursor}, {to} to {su}");
                assert!((2..=5).contains(&t.laid_last), "profile {n}, step {k}: {} of {blocks} blocks laid", t.laid_last);
            }
        }
    }

    /// Where the view and the cursor are in one block of a long history, a notch lays that
    /// once, and the paint behind it once for the cursor's row and once for the view.
    #[test]
    fn a_notch_within_a_block_lays_that_block_once() {
        let (w, h) = (600usize, 300usize);
        for (n, sheet) in both_profiles().iter().enumerate() {
            let mut gs = GlyphSource::new_vendored(1024);
            let mut cart = Cartoon::new();
            let mut v = vt::Vt::with_palette(40, 8, sheet.theme.terminal);
            v.set_capture_events(true);
            let mut p = kaua_term::Producer::new(&v);
            let mut t = Tile::new(40, 8, sheet.theme.terminal);
            let said = (0..3_000).map(|i| alloc::format!("{i}\r\n")).collect::<String>();
            seam_step(&mut t, &mut p, &mut v, (String::from("\x1b]1936;v1;zone;k=output\x1b\\") + &said).as_bytes());
            let step = 3 * gs.mono_cell().1;
            for lands in [0, 10] {
                let (mut flat, mut seq) = (Rows::default(), u64::MAX);
                t.refresh_selected(&mut flat, &mut seq, None);
                let mut sel = crate::select::Sel::at(flat.len() / 2, crate::select::Stamp::of(&t.scrollback, &flat));
                let mut su = 0;
                t.render(&mut cart, w, h, &mut gs, sheet, &mut su, selection_mark(&t.scrollback, &flat, &sel));
                let mut within = 0;
                for k in 0..60 {
                    if lands > 0 {
                        seam_step(&mut t, &mut p, &mut v, "so\r\n".repeat(lands).as_bytes());
                    }
                    t.refresh_selected(&mut flat, &mut seq, Some(&mut sel));
                    let one = |t: &Tile| t.frame.iter().filter(|&&(_, y, bh)| y < h as i32 && y + bh > 0).count() == 1;
                    let (alone, was) = (one(&t), su);
                    su += if k < 30 { step } else { -step };
                    t.laid_last = 0;
                    let to = t.follow(w, h, &mut gs, sheet, was, &mut su, &flat, sel.cursor(), None).unwrap_or(sel.cursor());
                    let notch = t.laid_last;
                    if to != sel.cursor() {
                        sel.go(to);
                    }
                    t.render(&mut cart, w, h, &mut gs, sheet, &mut su, selection_mark(&t.scrollback, &flat, &sel));
                    if alone && one(&t) {
                        within += 1;
                        let what = alloc::format!("profile {n}, {lands} rows, notch {k}: {notch} and {} blocks laid", t.laid_last);
                        // The live screen too; and in the notch what the new rows are in.
                        assert!(notch == 2 || lands > 0 && notch <= 4, "{what}");
                        assert_eq!(t.laid_last, 3, "{what}");
                    }
                }
                assert!(within > 30, "premise: {within} notches within a block");
            }
        }
    }

    /// The blocks of the history that the last frame of `t` shows, `h` high.
    fn blocks_shown(t: &Tile, h: usize) -> Vec<u64> {
        let shown = |&&(key, y, bh): &&(u64, i32, i32)| key != GRID_KEY && bh > 0 && y + bh >= 0 && y <= h as i32;
        t.frame.iter().filter(shown).map(|f| f.0).collect()
    }

    /// A key that takes the cursor out of the view moves that, and its frame lays no
    /// block more often than a notch's does: once to know where the cursor's row is, and
    /// what it shows once.
    #[test]
    fn a_key_that_scrolls_lays_what_shows_once() {
        let (w, h) = (600usize, 300usize);
        for (n, sheet) in both_profiles().iter().enumerate() {
            let mut gs = GlyphSource::new_vendored(1024);
            let mut r = Reader::new(40, 8, sheet);
            let said = (0..3_000).map(|i| alloc::format!("{i}\r\n")).collect::<String>();
            r.hears(&(String::from("\x1b]1936;v1;zone;k=output\x1b\\") + &said));
            r.puts_cursor(1500);
            r.sees(0, (w, h), &mut gs, sheet);
            let [mut moved, mut stood, mut apart] = [0; 3];
            for k in 0..400 {
                let to = if k < 200 { r.sel.cursor() + 3 } else { r.sel.cursor() - 3 };
                r.sel.go(to);
                let Some(Held { at: super::Place::Line(l), .. }) = r.t.held else { panic!("premise: held by a line of the history") };
                let (held, _, _) = r.t.stands().find(|s| s.1.id == l.block).expect("premise");
                let was = r.su;
                r.sees(was, (w, h), &mut gs, sheet);
                let shown = blocks_shown(&r.t, h);
                let marked = r.t.row_key(&r.flat, r.sel.cursor()).expect("premise").0;
                // The live screen, the cursor's block for its row, and one that the view
                // was held by and has left.
                let want = 2 + shown.len() + !shown.contains(&held) as usize;
                assert_eq!(r.t.laid_last, want, "profile {n}, key {k}: from {was} to {}, held in {held}, the cursor in {marked}, shown {shown:?}", r.su);
                moved += (r.su != was) as i32;
                stood += (r.su == was) as i32;
                apart += (held != marked && r.su != was) as i32;
            }
            assert!(moved > 300 && stood > 5 && apart > 5, "premise: {moved} {stood} {apart}");
            // The wheel in Insert mode, from there to the top and against it.
            let step = 3 * gs.mono_cell().1;
            let mut at_top = 0;
            for k in 0..60 {
                if k == 40 {
                    r.su = i32::MAX / 2;
                    r.t.render(&mut Cartoon::new(), w, h, &mut gs, sheet, &mut r.su, None);
                }
                let Some(Held { at: super::Place::Line(l), .. }) = r.t.held else { panic!("premise: held by a line of the history") };
                let (held, _, _) = r.t.stands().find(|s| s.1.id == l.block).expect("premise");
                let was = r.su;
                r.su += step;
                r.t.render(&mut Cartoon::new(), w, h, &mut gs, sheet, &mut r.su, None);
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
            let mut r = Reader::new(60, 8, sheet);
            if picture {
                assert!(r.t.place_image(1, 64, 60, vec![0xFF33_6699; 64 * 60]));
            }
            r.hears("\x1b]1936;v1;zone;k=output\x1b\\one\r\n\x1b]1936;v1;obj;type=inline-image;ref=00000000000000000000000000000001\x1b\\caption\x1b]1936;v1;/obj\x1b\\\r\n");
            let mut cart = Cartoon::new();
            for _ in 0..2 {
                r.t.render(&mut cart, w, h, &mut gs, sheet, &mut 0, None);
            }
            assert_eq!(!cart.blobs.blobs.is_empty(), picture, "premise");
            assert_eq!(r.t.laid_last, 1 + picture as usize + blocks_shown(&r.t, h).len());
        }
    }

    /// Esc and every key put the cursor out of the view until the next frame, and the
    /// wheel may be turned before that. One frame then shows what two do: the view goes
    /// to the cursor, and by the step from there.
    #[test]
    fn a_notch_may_come_before_the_frame_that_shows_the_cursor() {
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
            let mut both = [Reader::new(40, 8, sheet), Reader::new(40, 8, sheet)];
            for r in both.iter_mut() {
                r.hears(&first);
            }
            for k in 0..30 {
                // The wheel in Insert mode, and a frame of that.
                let to = step * next(60) as i32;
                let mut cart = Cartoon::new();
                for r in both.iter_mut() {
                    r.su = to;
                    r.t.let_go();
                    r.t.render(&mut cart, w, h, &mut gs, sheet, &mut r.su, None);
                }
                let many = next(4);
                let said = random_output(&mut next, 1, many);
                // The screen's row that Esc takes, or any other's.
                let row = if next(3) == 0 { usize::MAX } else { next(both[0].flat.len().max(1) as u32) as usize };
                for r in both.iter_mut() {
                    r.hears(&said);
                    r.puts_cursor(row);
                }
                let was = both[0].su;
                assert_eq!(was, both[1].su);
                let to = (was + step * [1, 1, 2, 5, -1, -1, -2][next(7) as usize]).max(0);
                if to == was {
                    continue;
                }
                let one = both[0].sees(to, (w, h), &mut gs, sheet);
                // Where the view would be if there were no cursor.
                let mut stands = both[1].su;
                let held = both[1].t.held;
                both[1].t.render(&mut cart, w, h, &mut gs, sheet, &mut stands, None);
                both[1].t.held = held;
                both[1].sees(was, (w, h), &mut gs, sheet);
                match both[1].su.cmp(&stands) {
                    core::cmp::Ordering::Greater => above += 1,
                    core::cmp::Ordering::Less => below += 1,
                    core::cmp::Ordering::Equal => within += 1,
                }
                let to2 = if to == 0 { 0 } else { (both[1].su + to - was).max(0) };
                let two = both[1].sees(to2, (w, h), &mut gs, sheet);
                let at = alloc::format!("seed {seed}, step {k}, from {was} to {to}, view {h}, the cursor from row {row}");
                assert_eq!((one.0, both[0].su, both[0].sel.cursor()), (two.0, both[1].su, both[1].sel.cursor()), "{at}");
                let differ = (0..h).find(|&y| one.1[y * w..][..w] != two.1[y * w..][..w]);
                assert_eq!(differ, None, "{at}: row {differ:?} of the view");
            }
        }
        assert!(above > 40 && below > 40 && within > 5, "premise: {above} {below} {within}");
    }

    /// Where the cursor goes with the wheel: nowhere from a row in view; else to
    /// the next row towards the view of which a frame says that it is in view.
    #[test]
    fn the_cursor_follows_to_the_nearest_row_in_view() {
        let (w, h) = (264usize, 200usize);
        for (n, sheet) in both_profiles().iter().flat_map(|s| [s, s]).enumerate() {
            let mut gs = GlyphSource::new_vendored(1024);
            let mut cart = Cartoon::new();
            let mut t = tall_things(sheet, n % 2 == 1);
            assert_eq!(t.scrollback.frozen_blocks().len() > 7, n % 2 == 1, "premise: each in a block of its own");
            let flat = Rows::of(&t.scrollback, t.grid.dims().1);
            let top = t.render(&mut cart, w, h, &mut gs, sheet, &mut 0, None) - h as i32;
            let (mut stayed, mut went, mut unseen, mut stops) = (0, 0, 0, 0);
            for at in (0..top + 90).step_by(593).chain([sheet.pad_bottom + 1, 30, 60]) {
                // Which way a row pulls the view, and to where; None of one that shows
                // nothing.
                let (pull, views): (Vec<Option<core::cmp::Ordering>>, Vec<i32>) = (0..flat.len())
                    .map(|i| {
                        let mark = selection_mark(&t.scrollback, &flat, &crate::select::Sel::at(i, crate::select::Stamp::default()));
                        let (mut su, want) = (at, at.min(top));
                        t.held = None;
                        t.render(&mut cart, w, h, &mut gs, sheet, &mut su, mark);
                        let shows = cart.ops.iter().any(|o| matches!(o, Op::Rect { x: 0, color, .. } if *color == sheet.sel_bg));
                        (shows.then_some(su.cmp(&want)), if shows { su } else { 0 })
                    })
                    .unzip();
                for c in (0..flat.len()).step_by(3).chain([flat.len() - 1]) {
                    // From a view that has the cursor's row in it.
                    let (was, mut su) = (views[c], at);
                    t.held = None;
                    let to = t.follow(w, h, &mut gs, sheet, was, &mut su, &flat, c, None).unwrap_or(c);
                    let what = alloc::format!("profile {n}, {at} up, from row {c} to {to}: {pull:?}");
                    // A row that shows nothing is where the text ends.
                    let behind = if at.min(top) > sheet.pad_bottom { core::cmp::Ordering::Less } else { core::cmp::Ordering::Equal };
                    let from = pull[c].unwrap_or(behind);
                    unseen += pull[c].is_none() as i32;
                    if to == c {
                        // There is none beyond the first row, nor beyond the last.
                        let beyond = if c == 0 { core::cmp::Ordering::Less } else { core::cmp::Ordering::Greater };
                        assert!(from == core::cmp::Ordering::Equal || from == beyond && (c == 0 || c == flat.len() - 1), "{what}");
                        stayed += 1;
                        continue;
                    }
                    assert!(from != core::cmp::Ordering::Equal, "{what}");
                    assert_eq!(to < c, from == core::cmp::Ordering::Less, "{what}");
                    let between = if to < c { to + 1..c } else { c + 1..to };
                    assert!(between.into_iter().all(|i| pull[i].is_none_or(|p| p == from)), "{what}");
                    if pull[to] == Some(from) {
                        // It stops at the row before the next, which is more than a view away.
                        let next = if to < c { (0..to).rev().find(|&i| pull[i].is_some()) } else { (to + 1..pull.len()).find(|&i| pull[i].is_some()) };
                        assert!(next.is_some_and(|i| pull[i] != Some(from) && views[i].abs_diff(was) > h as u32), "{what}");
                        stops += 1;
                    }
                    went += 1;
                }
            }
            assert!(stayed > 5 && went > 100 && unseen > 5 && stops < went / 4, "premise: {stayed} {went} {unseen} {stops}");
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
            let content = t.render(&mut cart, w, h, &mut gs, sheet, &mut su, None);
            let top = (1..content)
                .find_map(|up| {
                    (su, t.held) = (up, None);
                    t.render(&mut cart, w, h, &mut gs, sheet, &mut su, None);
                    pieces_seen(&t, (w, h), sheet, &mut gs).first().filter(|p| p.1 == "caption 2").map(|p| p.0)
                })
                .expect("premise: a view that begins at the second caption");
            for id in [1u128, 2] {
                assert!(t.place_image(id, 30, 300 + id as u32, vec![0xFF33_6699; 30 * (300 + id as usize)]));
            }
            t.render(&mut cart, w, h, &mut gs, sheet, &mut su, None);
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
                    t.render(&mut cart, w, h, &mut gs, sheet, &mut su, None);
                    su += -400 - place(&t, &mut gs).0;
                    t.held = None;
                    t.render(&mut cart, w, h, &mut gs, sheet, &mut su, None);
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
                        t.render(&mut cart, w2, h, &mut gs, sheet, &mut su, None);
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
                t.render(&mut cart, w, 200, &mut gs, sheet, &mut 0, None);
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
                t.render(&mut cart, 264, 200, &mut gs, &sheet, &mut 0, None);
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
            t.render(&mut cart, 264, 200, &mut gs, &sheet, &mut 0, None);
            seam_step(&mut t, &mut p, &mut v, (z("zone;k=output") + "\x1b[H\x1b[2J\r\nd").as_bytes());
            assert!(t.live_block().0.badges.is_empty(), "forgotten: {forget}");
            assert_eq!(flow_text(&t, &sheet, &mut gs), ["a", "BADGE", "", "d"], "forgotten: {forget}");
            t.render(&mut cart, 264, 200, &mut gs, &sheet, &mut 0, None);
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
            t.render(&mut cart, 264, 200, &mut gs, &sheet, &mut 0, None);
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
            t.render(&mut cart, 264, 200, &mut gs, &sheet, &mut 0, None);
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
        t.render(&mut cart, 264, 200, &mut gs, &both_profiles()[0], &mut 0, None);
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
            t.render(&mut cart, 264, 600, &mut gs, &sheet, &mut 0, None);
            let (one, rest) = rest.split_at("9000\r\n".len());
            seam_step(&mut t, &mut p, &mut v, one.as_bytes());
            t.render(&mut cart, 264, 600, &mut gs, &sheet, &mut 0, None);
            assert!((1..=3 * 256).contains(&t.laid_items_last), "{} lines laid for one more", t.laid_items_last);
            seam_step(&mut t, &mut p, &mut v, rest.as_bytes());
            for _ in 0..2 {
                t.render(&mut cart, 264, 600, &mut gs, &sheet, &mut 0, None);
            }
            for key in ["l", "s"] {
                seam_step(&mut t, &mut p, &mut v, key.as_bytes());
                t.render(&mut cart, 264, 600, &mut gs, &sheet, &mut 0, None);
                assert!((1..=2 * 256).contains(&t.laid_items_last), "{} lines laid", t.laid_items_last);
            }
            // A line that lands lays its block, and the one it shows with.
            seam_step(&mut t, &mut p, &mut v, seam_command("", "one\r\n").as_bytes());
            t.render(&mut cart, 264, 600, &mut gs, &sheet, &mut 0, None);
            assert!((1..=3 * 256).contains(&t.laid_items_last), "{} lines laid", t.laid_items_last);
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
                    t.render(&mut cart, w, h, &mut gs, &sheet, &mut su, None);
                    for &(key, _, tall) in t.frame.iter().filter(|f| f.0 != GRID_KEY) {
                        let i = t.block_painted(key).unwrap();
                        assert_eq!(t.key_painted(i), Some(key));
                        let laid = t.lay_painted(i, &sheet, &mut gs, View::ALL, None).unwrap();
                        assert_eq!(laid.height, tall, "profile {n}, {long} characters, {up} up, block {key}");
                        let b = if i == usize::MAX { t.scrollback.open_block() } else { &t.scrollback.frozen_blocks()[i] };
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
            t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0, None);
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
            t.render(&mut cart, 264, 300, &mut gs, &sheet, &mut 0, None);
            let &(key, top, _) = t.frame.first().unwrap();
            let laid = t.lay_painted(t.block_painted(key).unwrap(), &sheet, &mut gs, View::ALL, None).unwrap();
            let lines: Vec<_> = laid.lines.iter().filter(|l| l.segs.iter().any(|s| s.obj != 0)).collect();
            assert!(key != GRID_KEY && lines.len() >= 3, "premise: a run of {} lines in the history", lines.len());
            let (x, y, w, h) = run_rect(&laid, lines[0].src_item, lines[0].src_row, lines[0].segs.iter().find(|s| s.obj != 0).unwrap().obj).unwrap();
            assert!(h > lines[0].h * 2, "premise: its rectangle is of all its lines");
            for l in lines {
                let at = l.segs.iter().find(|s| s.obj != 0).unwrap().x + 2;
                assert_eq!(t.object_at(at, top + l.y + l.h / 2, &sheet, &mut gs), Some(((x, top + y, w, h), ("path", name.as_str()))));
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
            t.render(&mut cart, w, h, &mut gs, &sheet, &mut su, None);
            let places = |l: &LaidBlock| l.lines.iter().map(|l| (l.y, l.segs.iter().map(|s| s.x).collect::<Vec<_>>())).collect::<Vec<_>>();
            let mut parts = BTreeSet::new();
            for (key, laid) in whole_flow(&t, t.painted.width, &sheet, &mut gs).iter().filter(|f| f.0 != GRID_KEY) {
                let again = t.lay_painted(t.block_painted(*key).unwrap(), &sheet, &mut gs, View::ALL, None).unwrap();
                assert_eq!(places(&again), places(laid), "it is laid again as it was");
                parts.extend(laid.lines.iter().filter(|l| l.src_row != usize::MAX).map(|l| (l.src_item, l.segs.iter().map(|s| s.x).max())));
            }
            assert!(parts.len() == 2 && parts.iter().map(|p| p.1).collect::<BTreeSet<_>>().len() == 2, "premise: two parts, each with its columns: {parts:?}");
            let found = |t: &Tile, gs: &mut GlyphSource| -> Vec<Option<(Rect, String)>> {
                let points = (0..h as i32).step_by(29).flat_map(|y| (0..w as i32).step_by(6).map(move |x| (x, y)));
                points.map(|(x, y)| t.object_at(x, y, &sheet, gs).map(|(r, o)| (r, String::from(o.1)))).collect()
            };
            let lefts = |found: &[Option<(Rect, String)>]| found.iter().flatten().map(|f| f.0.0).collect::<BTreeSet<_>>();
            let was = found(&t, &mut gs);
            assert!(was.iter().flatten().count() > 100 && lefts(&was).len() == 2, "premise: two columns of objects");
            let left = t.scrollback.rows_left();
            seam_step(&mut t, &mut p, &mut v, rows("halcyond", 140..150).as_bytes());
            assert_eq!(t.scrollback.rows_left(), left + 10, "premise: ten rows left the grid");
            assert_eq!(found(&t, &mut gs), was);
            t.render(&mut cart, w, h, &mut gs, &sheet, &mut su, None);
            assert_ne!(lefts(&found(&t, &mut gs)), lefts(&was), "premise: the columns are others now");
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
        t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0, None);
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
        // A run of the grid is where the picture has it, if it has it.
        let runs = (0..8).flat_map(|r| t.grid_runs(r).into_iter().map(move |run| (r, run)));
        let seen: Vec<_> = runs.map(|(r, run)| (t.grid_run_rect(r, run), String::from(t.grid_run_obj(r, run).unwrap().1))).collect();
        assert!(seen.len() == 5, "premise: {seen:?}");
        for (rect, text) in seen {
            let (x, y, _, h) = rect.unwrap();
            assert_eq!(t.grid_click(x, y + h / 2), Some((rect.unwrap(), ("path", text.as_str()))));
        }
        // The block that was open then has ended since: it is still the one.
        let id = t.scrollback.open_block().id;
        seam_step(&mut t, &mut p, &mut v, all[end..].as_bytes());
        assert_ne!(t.scrollback.open_block().id, id, "premise: another block is open");
        let i = t.block_painted(u64::MAX).unwrap();
        assert_eq!(t.scrollback.frozen_blocks()[i].id, id);
        assert_eq!((t.key_painted(i), t.block_painted(id)), (Some(u64::MAX), Some(i)));
        // The grid cut anew, and not painted: the picture still says what was
        // under the pointer, and a row of the grid is no row of it any more.
        t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0, None);
        let tail = t.frame.iter().find(|f| f.0 == GRID_KEY).unwrap().1;
        let picture = |t: &Tile| (tail..h as i32).map(|y| t.grid_click(24, y - tail).map(|(q, (_, f))| (q, String::from(f)))).collect::<Vec<_>>();
        let rects = |t: &Tile| (0..8).flat_map(|r| t.grid_runs(r).into_iter().map(move |run| (r, run))).map(|(r, o)| t.grid_run_rect(r, o)).collect::<Vec<_>>();
        let was = picture(&t);
        assert!(was.iter().any(|p| p.is_some()) && rects(&t).iter().all(|r| r.is_some()), "premise");
        t.resize(50, 8);
        assert_eq!(picture(&t), was);
        assert!(!rects(&t).is_empty() && rects(&t).iter().all(|r| r.is_none()), "{:?}", rects(&t));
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
            t.render(&mut cart, w, h, &mut gs, &sheet, &mut su, None);
            assert!(matches!(t.held.unwrap().at, Place::Row { .. }), "premise: a row of the screen");
            let was = pieces_seen(&t, (w, h), &sheet, &mut gs).swap_remove(0);
            for i in 0..30 {
                seam_step(&mut t, &mut p, &mut v, lines(30 + i * 100, 130 + i * 100).as_bytes());
            }
            t.render(&mut cart, w, h, &mut gs, &sheet, &mut su, None);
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
            t.render(&mut cart, w, h, &mut gs, &sheet, &mut su, None);
            su = 400;
            t.render(&mut cart, w, h, &mut gs, &sheet, &mut su, None);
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
                heights.push(t.render(&mut cart, w, h, &mut gs, &sheet, &mut su, None));
                assert_eq!(first(&t, w, &mut gs), was, "the picture is there: {there}");
            }
            assert!(heights[1] > heights[0] + 50, "premise: the picture is high");
            // Half as wide: every line has more pieces, and the same one is
            // the first.
            let content = t.render(&mut cart, w / 2, h, &mut gs, &sheet, &mut su, None);
            let now = first(&t, w / 2, &mut gs);
            assert_eq!((&now.1, now.2), (&was.1, was.2));
            assert!(content > heights[1] * 3 / 2, "premise: the history is longer");
            t.render(&mut cart, w, h, &mut gs, &sheet, &mut su, None);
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
        t.render(&mut cart, w, h, &mut gs, &sheet, &mut su, None);
        assert!(matches!(t.held.unwrap().at, Place::Line(l) if l.item > 10), "premise");
        t.forget_history();
        say(&mut t, 90);
        let content = t.render(&mut cart, w, h, &mut gs, &sheet, &mut su, None);
        assert_eq!(su, content - h as i32, "the oldest row");
        // The wheel goes on from there, also when that row is gone by the next frame.
        t.forget_history();
        say(&mut t, 80);
        su -= 42;
        let content = t.render(&mut cart, w, h, &mut gs, &sheet, &mut su, None);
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
        let cold = t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0, None);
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
        let warm = t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0, None);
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
        let top = t.render(&mut cart, w, h, &mut gs, &sheet, &mut su, None);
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
        let grown = t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0, None);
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
            t.render(&mut cart, 264, 100, &mut gs, sheet, &mut 0, None);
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
            t.render(&mut cart, 264, 80, &mut gs, &sheet, &mut 0, None);
            assert!(t.laid_last >= 50, "premise: {} blocks laid", t.laid_last);
            for _ in 0..3 {
                push_history(&mut t, 1, 3, 'b');
                let got = t.render(&mut cart, 264, 80, &mut gs, &sheet, &mut 0, None);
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
            full().render(&mut cart, 264, 80, &mut gs, &sheet, &mut 0, None);
            let mut t = full();
            let ((), most, held) = crate::short::peak(|| {
                t.render(&mut cart, 264, 80, &mut gs, &sheet, &mut 0, None);
            });
            assert!(t.heights.len() > 1000, "premise: all of it is placed");
            assert!(held <= 220 << 10 && most <= 380 << 10, "{held} bytes are held, {most} for a moment");
            for up in [0, 5000] {
                push_history(&mut t, 1, 1, 'a');
                let ((), most, _) = crate::short::peak(|| {
                    t.render(&mut cart, 264, 80, &mut gs, &sheet, &mut { up }, None);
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
        let _ = t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0, None);
        assert_eq!(t.heights.len(), 4 + 1);
        push_history(&mut t, 8, 2, 'b');
        assert_eq!(
            t.scrollback.frozen_blocks().len(),
            5,
            "the block cap evicted"
        );
        let got = t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0, None);
        assert_eq!(t.heights.len(), 5 + 1);
        let ids: Vec<u64> = t.scrollback.frozen_blocks().iter().map(|b| b.id).collect();
        let cached: Vec<u64> = t.heights.iter().take(5).map(|at| at.id).collect();
        assert_eq!(cached, ids, "the cache is aligned to the frozen deque");
        assert_eq!(got, full_height(&t, w, &mut gs, &sheet));

        // A different width invalidates every cached height (a reflow).
        let w2 = (30 * cw) as usize;
        let narrow = t.render(&mut cart, w2, h, &mut gs, &sheet, &mut 0, None);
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
        t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0, None);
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
        let after = t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0, None);
        assert_eq!(t.heights[0].badge, Some(2), "the cache re-keyed on the exit");
        assert!(
            t.heights[0].height > before,
            "the badge line grew the block ({} > {before})",
            t.heights[0].height
        );
        assert_eq!(after, full_height(&t, w, &mut gs, &sheet));
    }

    #[test]
    fn a_mark_drags_the_view_to_its_row_and_the_frame_maps_every_block() {
        // H-4d: the Normal-mode cursor is visible after every render (Helix:
        // the view follows the cursor), the block frame covers the whole
        // history in transcript order (the click hit map), and a marked row
        // paints its band.
        let mut gs = GlyphSource::new_vendored(512);
        let sheet = crate::layout::daylight_sheet(100);
        let (cw, ch, _) = gs.mono_cell();
        let mut t = history_tile(20, 4, 1000);
        push_history(&mut t, 40, 3, 'm');
        let ids: Vec<u64> = t.scrollback.frozen_blocks().iter().map(|b| b.id).collect();
        let mut cart = Cartoon::new();
        // A 12-row view over a 4-row grid: eight rows of history show.
        let (w, h) = ((20 * cw) as usize, (12 * ch) as usize);
        let viewh = h as i32;
        let band = |cart: &Cartoon| {
            cart.ops
                .iter()
                .any(|o| matches!(o, Op::Rect { color, .. } if *color == sheet.sel_bg))
        };

        // Unmarked, at the bottom: every block is in the frame, in order, y
        // ascending without overlap; the oldest is above the view, the
        // newest frozen one in it; no band.
        let mut su = 0;
        t.render(&mut cart, w, h, &mut gs, &sheet, &mut su, None);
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
        assert!(
            newest.1 >= 0 && newest.1 + newest.2 <= viewh,
            "the newest frozen block is in view: y={} h={}",
            newest.1,
            newest.2
        );
        assert_eq!(t.hit(newest.1), Some((newest.0, newest.1)));
        assert_eq!(t.hit(newest.1 + newest.2 - 1), Some((newest.0, newest.1)));
        assert_eq!(
            t.hit(t.frame[0].1 - 1),
            None,
            "the leading gap hits nothing"
        );
        assert!(!band(&cart), "no band without a mark");

        // A mark on the oldest block's first line drags the view up to it and
        // paints the band.
        let mark = Mark {
            block: ids[0],
            item: 0,
            row: usize::MAX,
            obj: None,
        };
        t.render(&mut cart, w, h, &mut gs, &sheet, &mut su, Some(mark));
        assert!(su > 0, "the view scrolled up: {}", su);
        // The MARKED ROW is in view -- not the whole block. row=usize::MAX
        // resolves (via laid_line_for) to item 0's line, a proportional body
        // line now (14.13, ~15px), SHORTER than the mono cell (`ch`=22), so
        // `ch` is no longer a valid row-height proxy; a 3-line block trails
        // below the row and need not fit. Take the row's actual span.
        let oldest = t.frame[0];
        let olb = t.lay_painted(0, &sheet, &mut gs, View::ALL, None).unwrap();
        let (ory, orh) = laid_line_for(&olb, 0, usize::MAX).unwrap();
        assert!(
            oldest.1 + ory >= 0 && oldest.1 + ory + orh <= viewh,
            "the oldest block's marked row is in view: rowy={} rowh={}",
            oldest.1 + ory,
            orh
        );
        assert!(band(&cart), "the marked row paints its band");

        // A mark back on the newest frozen block drags the view down again:
        // the marked row is visible, and the offset written back is within
        // the content.
        let mark = Mark {
            block: *ids.last().unwrap(),
            item: 0,
            row: usize::MAX,
            obj: None,
        };
        t.render(&mut cart, w, h, &mut gs, &sheet, &mut su, Some(mark));
        let newest = t.frame[ids.len() - 1];
        let nlb = t.lay_painted(ids.len() - 1, &sheet, &mut gs, View::ALL, None).unwrap();
        let (nry, nrh) = laid_line_for(&nlb, 0, usize::MAX).unwrap();
        assert!(
            newest.1 + nry >= 0 && newest.1 + nry + nrh <= viewh,
            "the newest block's marked row is back in view: rowy={} rowh={}",
            newest.1 + nry,
            nrh
        );
        assert!(
            (0..viewh * 40).contains(&su),
            "the offset is clamped: {}",
            su
        );
        assert!(band(&cart));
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
        let runs = t.grid_runs(0);
        assert_eq!(runs.len(), 1, "one run on the grid row: {:?}", runs);
        assert_eq!(runs[0], 1);
        assert_eq!(t.grid_run(0, 1).map(|(c, n, _)| (c, n)), Some((0, 3)));
        assert_eq!(t.grid_run_obj(0, 1), Some(("path", "/bin")));
        assert_eq!((t.grid_click(15, 3), t.grid_run_rect(0, 1)), (None, None), "nothing was painted");
        assert!(t.grid_runs(1).is_empty());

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
        let run = |t: &Tile, block: usize, item: usize| {
            let runs = crate::menu::runs_on_row(&t.scrollback, crate::select::FlatRow { block, item, row: usize::MAX });
            assert_eq!(runs.len(), 1, "the scrolled row keeps its run: {runs:?}");
            crate::menu::obj_of(&t.scrollback, block, runs[0]).map(|(ty, r)| (String::from(ty), String::from(r)))
        };
        let bin = Some((String::from("path"), String::from("/bin")));
        assert_eq!(t.scrollback.frozen_blocks()[0].id, b0);
        assert_eq!(run(&t, 0, 1), bin);
        assert_eq!(t.scrollback.frozen_blocks()[0].objs.len(), 1, "nothing is copied");
        assert!(t.scrollback.open_block().items.is_empty() && t.scrollback.open_block().objs.is_empty());
        // Once b0 is no more than its objects, the row lands in the block that
        // is there, and its object is copied into it.
        t.scrollback.forget(&t.spans.named());
        let row = vec![cs('b', 1), cs('i', 1), cs('n', 1)];
        t.apply(scrolled(&t, vec![false], vec![row]));
        assert_eq!(run(&t, usize::MAX, 0), bin);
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
        t.apply(Record::Control(Control::Osc1936Raw {
            serial: 1,
            frame: b"\x1b]1936;v1;obj;type=path;ref=/bin\x1b\\".to_vec(),
        }));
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
        // Render populates the proportional cache (live_laid Some).
        let mut cart = Cartoon::new();
        let (w, h) = (16 * 8, 4 * 20);
        t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0, None);

        // The run's tail-relative rect is proportional (a real x-extent, one
        // laid line high), and its centre inverts back to (row 0, key 1).
        let (rx, ry, rw, rh) = t.grid_run_rect(0, 1).expect("the run has a rect");
        assert!(rw > 0 && rh > 0, "a non-empty proportional rect: {rw}x{rh}");
        let (cx, cy) = (rx + rw / 2, ry + rh / 2);
        assert_eq!(
            t.grid_click(cx, cy),
            Some(((rx, ry, rw, rh), ("path", "/bin"))),
            "a click on 'bin' inverts to its run"
        );
        assert_eq!(
            t.grid_run_obj(0, 1),
            Some(("path", "/bin")),
            "the returned key resolves the obj"
        );
        // A click far right of every glyph, or below the trimmed tail, hits no
        // run (the proportional inverse finds no cell there).
        assert_eq!(t.grid_click(w as i32 - 1, cy), None, "past the content");
        assert_eq!(t.grid_click(cx, h as i32 - 1), None, "below the tail");

        // An app's frame has nothing to click.
        t.apply(Record::Mode(ScreenMode::AltScreen));
        repaint_unchanged(&mut t);
        t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0, None);
        assert_eq!((t.hit(5), t.grid_click(5, 5), t.grid_run_rect(0, 1)), (None, None, None));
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
        t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0, None);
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

        // The keyboard path (cell spans) names each row's own object.
        assert_eq!(t.grid_run_obj(1, 1), Some(("pid", "200")));
        assert_eq!(t.grid_run_obj(0, 1), Some(("pid", "100")));

        let mut cart = Cartoon::new();
        let (_, ch, _) = gs.mono_cell();
        let (w, h) = (320usize, (4 * ch) as usize);
        t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0, None);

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
        // And row 1's run rect sits on row 1's laid line, not row 0's.
        let r0 = t.grid_run_rect(0, 1).expect("row 0 rect");
        let r1 = t.grid_run_rect(1, 1).expect("row 1 rect");
        assert_ne!(r0.1, r1.1, "row 0 and row 1 rects sit on different laid lines: {:?} vs {:?}", r0, r1);
        assert_eq!(r1.1, row1.y, "row 1's rect is row 1's laid line");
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
        assert_eq!(t.grid_run_obj(1, 3), Some(("path", "/bb")));

        let mut cart = Cartoon::new();
        let (_, ch, _) = gs.mono_cell();
        let (w, h) = (320usize, (4 * ch) as usize);
        t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0, None);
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
            .flat_map(|b| &b.items)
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
                .flat_map(|b| &b.items).filter(|i| matches!(i, Item::Rule)).count();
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
            t.render(&mut c, w, h, gs, sheet, &mut 0, None);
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
            t.render(&mut c, w, h, gs, sheet, &mut 0, None);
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
        // A marked row is `a_band_shows_on_the_ground_of_every_row`'s.
        for su0 in [0, 37] {
            let mut cart = Cartoon::new();
            let mut su = su0;
            let content = t.render(&mut cart, w, hh, &mut gs, sheet, &mut su, None);
            hash_cart(&cart, content, su);
        }
        t.apply(Record::Mode(ScreenMode::AltScreen));
        repaint_unchanged(&mut t);
        let mut cart = Cartoon::new();
        let content = t.render(&mut cart, w, hh, &mut gs, sheet, &mut 0, None);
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
        let content = t.render(&mut cart, w, h, &mut gs, &s, &mut 0, None);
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
        let content = t.render(&mut cart, w, h, &mut gs, &s, &mut su, None);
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
        t.render(&mut cart, w, h, &mut gs, &s, &mut su, None);
        let (_, y2, th2) = thumb(&cart).expect("the thumb");
        assert!(y2 + th2 < h as i32 - 4, "not at the end while in history");
        assert_eq!(th2, th);
        // Legacy: neither the paddings nor the lane.
        let l = crate::layout::daylight_sheet(100);
        let mut t = history_tile(60, 30, 64);
        push_history(&mut t, 62, 1, 'h');
        let mut cart = Cartoon::new();
        t.render(&mut cart, w, h, &mut gs, &l, &mut 0, None);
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
            let content = t.render(&mut cart, w, h, &mut gs, &s, &mut 0, None);
            assert!(content > h as i32, "w={w}: the premise, an overflow");
            assert!(t.lane_passes >= 1 && t.lane_passes <= 3, "w={w}: {} passes", t.lane_passes);
            assert!(t.lane, "w={w}: an overflow reserves the lane");
            let lane = t.lane;
            let mut cart = Cartoon::new();
            t.render(&mut cart, w, h, &mut gs, &s, &mut 0, None);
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
        t.render(&mut cart, w, h, &mut gs, &s, &mut 0, None);
        assert!(t.lane);
        let laid_first = t.laid_last;
        t.render(&mut cart, w, h, &mut gs, &s, &mut 0, None);
        assert!(t.lane);
        assert!(t.laid_last < laid_first, "the second frame lays no frozen block again ({} < {})", t.laid_last, laid_first);
        // A view tall enough for everything: the lane clears and the
        // blocks re-lay at the full width.
        t.render(&mut cart, w, h * 40, &mut gs, &s, &mut 0, None);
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
        t.render(&mut cart, w, h, &mut gs, &s, &mut 0, None);
        assert!(matches!(cart.ops.first(), Some(Op::Clear { color }) if *color == s.theme.terminal.bg), "terminal_bg");
        assert!(!cart.ops.iter().any(|op| matches!(op, Op::Rect { color, .. } if *color == s.theme.terminal.bg)), "no per-cell rect on the ground");
        let ids: Vec<u32> = cart.runs.iter().map(|r| r.glyph).collect();
        assert!(ids.contains(&id_i) && ids.contains(&id_r), "the italic cell paints the Italic face, the roman the Regular ({ids:?})");
        assert!(!ids.contains(&id_x_roman));
        // Legacy: the surface, and the Regular for both.
        let l = crate::layout::daylight_sheet(100);
        let mut cart = Cartoon::new();
        t.render(&mut cart, w, h, &mut gs, &l, &mut 0, None);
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
        assert_eq!(
            t.grid_run_obj(0, 1),
            Some(("path", "/bin")),
            "and its path still resolves"
        );
        // Leaving the grid later, the row brings its object along.
        t.apply(scrolled(&t, vec![false], vec![vec![cs('b', 1), cs('i', 1), cs('n', 1)]]));
        let fr = crate::select::FlatRow {
            block: usize::MAX,
            item: 0,
            row: usize::MAX,
        };
        let runs = crate::menu::runs_on_row(&t.scrollback, fr);
        assert_eq!(runs.len(), 1, "{:?}", runs);
        assert_eq!(
            crate::menu::obj_of(&t.scrollback, usize::MAX, runs[0]),
            Some(("path", "/bin"))
        );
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

    #[test]
    fn a_normal_mode_selection_follows_a_scroll_off_through_the_tile() {
        // The tile path end to end: the producer's ScrollOff, then the repaint
        // that shows the rows gone, through Tile::apply, the flat list re-read
        // the way the session reads it.
        use crate::select::{refresh, FlatRow, Sel, Stamp, GRID_BLOCK};
        let cs = |ch: char| Cell {
            ch,
            fg: 0xFFFFFF,
            bg: 0,
            attrs: 0,
            span: 0,
        };
        let row = |item: usize| FlatRow {
            block: GRID_BLOCK,
            item,
            row: usize::MAX,
        };
        let mut t = daylight_tile(8, 4);
        // a wraps into b; then c and d.
        t.apply(Record::CellDiff {
            changed: vec![(0, 0, cs('a')), (1, 0, cs('b')), (2, 0, cs('c')), (3, 0, cs('d'))],
            cursor: (3, 1, true),
            wrapped: vec![true, false, false, false],
            top_continues: false,
        });
        let (mut flat, mut seq) = (Rows::default(), u64::MAX);
        refresh(&t.scrollback, Some(4), &mut flat, &mut seq, None);
        let mut sel = Sel::at(3, Stamp::of(&t.scrollback, &flat));
        sel.anchor = Some(1);
        // Three rows leave; the first two are one wrapped line, so they make
        // two history rows -- a list only clamped, or shifted by what the
        // history gained, lands on other rows.
        t.apply(scrolled(&t, vec![true, false, false], vec![vec![cs('a')], vec![cs('b')], vec![cs('c')]]));
        refresh(&t.scrollback, Some(4), &mut flat, &mut seq, Some(&mut sel));
        assert_eq!(flat.len(), 2 + 1, "two history rows, then what is left of the screen");
        assert_eq!(
            flat.get(&t.scrollback, sel.cursor).unwrap(),
            row(0),
            "d is the one row that is left, and the cursor is on it before the repaint"
        );
        assert_eq!(sel.anchor, Some(0), "and the anchor on b");
        t.apply(Record::CellDiff {
            changed: vec![(0, 0, cs('d')), (1, 0, cs(' ')), (2, 0, cs(' ')), (3, 0, cs(' '))],
            cursor: (0, 1, true),
            wrapped: vec![false; 4],
            top_continues: false,
        });
        refresh(&t.scrollback, Some(4), &mut flat, &mut seq, Some(&mut sel));
        assert_eq!(flat.get(&t.scrollback, sel.cursor).unwrap(), row(0), "the repaint moves nothing");
        assert_eq!(
            sel.anchor,
            Some(0),
            "grid row 1, the wrapped line's second half, is in the history row its line joined"
        );
    }

    #[test]
    fn a_resize_restarts_grid_ends_at_the_prompt_and_its_shed_rows_arrive_once() {
        // The session's resize path, Tile::resize_selected: the reflow drops
        // rows off the top that the producer's ScrollOff delivers after it;
        // they left the grid once.
        use crate::select::{refresh, row_text, FlatRow, Sel, Stamp, GRID_BLOCK};
        let cs = |ch: char| Cell {
            ch,
            fg: 0xFFFFFF,
            bg: 0,
            attrs: 0,
            span: 0,
        };
        let mut t = daylight_tile(8, 4);
        t.apply(Record::CellDiff {
            changed: vec![(0, 0, cs('y')), (1, 0, cs('z')), (2, 0, cs('a')), (3, 0, cs('b'))],
            cursor: (3, 1, true),
            wrapped: vec![false; 4],
            top_continues: false,
        });
        let (mut flat, mut seq) = (Rows::default(), u64::MAX);
        refresh(&t.scrollback, Some(4), &mut flat, &mut seq, None);
        let mut sel = Sel::at(1, Stamp::of(&t.scrollback, &flat));
        sel.anchor = Some(3);
        // Two lines scroll y and z off, and the repaint shows it, before the
        // list is re-read: the cursor's row is history row 1 now, no grid row.
        t.apply(scrolled(&t, vec![false, false], vec![vec![cs('y')], vec![cs('z')]]));
        t.apply(Record::CellDiff {
            changed: vec![(0, 0, cs('a')), (1, 0, cs('b')), (2, 0, cs('c')), (3, 0, cs('d'))],
            cursor: (3, 1, true),
            wrapped: vec![false; 4],
            top_continues: false,
        });
        t.resize_selected(8, 2, &mut flat, &mut seq, Some(&mut sel));
        assert_eq!(t.grid.cursor().0, 1, "premise: the prompt is grid row 1");
        assert_eq!(
            t.scrollback.rows_scrolled(),
            4,
            "premise: the reflow dropped two rows"
        );
        let prompt = FlatRow {
            block: GRID_BLOCK,
            item: 1,
            row: usize::MAX,
        };
        // The producer's reply: the two rows the reflow dropped, the ack, the
        // repaint.
        t.apply(scrolled(&t, vec![false, false], vec![vec![cs('a')], vec![cs('b')]]));
        refresh(&t.scrollback, Some(2), &mut flat, &mut seq, Some(&mut sel));
        assert_eq!(flat.len(), 4 + 2, "four history rows, then the grid");
        assert_eq!(sel.cursor, 1, "the cursor was on history row 1 at the resize and stays there");
        assert_eq!(row_text(&t.scrollback, flat.get(&t.scrollback, sel.cursor).unwrap()).trim_end(), "z");
        assert_eq!(
            sel.anchor.map(|a| flat.get(&t.scrollback, a).unwrap()),
            Some(prompt),
            "the anchor was on the grid: it starts again at the prompt, and the rows arriving after leave it there"
        );
        t.apply(Record::Control(Control::WinsizeAck));
        t.apply(whole_grid(8, &[("c", false), ("d", false)], (1, 1), false));
        refresh(&t.scrollback, Some(2), &mut flat, &mut seq, Some(&mut sel));
        assert_eq!(t.scrollback.rows_scrolled(), 4, "premise: the repaint settled nothing");
        assert_eq!(sel.cursor, 1, "and moved nothing");
        assert_eq!(sel.anchor.map(|a| flat.get(&t.scrollback, a).unwrap()), Some(prompt));
    }

    #[test]
    fn a_narrowing_resize_restamps_the_selection_before_its_shed_rows_arrive() {
        // A width change alone keeps the grid's height, so only the shed's
        // seq bump makes the list re-read at the resize; the rows the reflow
        // dropped then arrive without moving the selection off the prompt.
        use crate::select::{refresh, FlatRow, Sel, Stamp, GRID_BLOCK};
        let cs = |ch: char| Cell {
            ch,
            fg: 0xFFFFFF,
            bg: 0,
            attrs: 0,
            span: 0,
        };
        let mut t = daylight_tile(8, 4);
        let mut changed = Vec::new();
        for (r, ch, n) in [(0u16, 'a', 8u16), (1, 'b', 8), (2, 'c', 2), (3, 'd', 2)] {
            changed.extend((0..n).map(|c| (r, c, cs(ch))));
        }
        t.apply(Record::CellDiff {
            changed,
            cursor: (3, 2, true),
            wrapped: vec![false; 4],
            top_continues: false,
        });
        let (mut flat, mut seq) = (Rows::default(), u64::MAX);
        refresh(&t.scrollback, Some(4), &mut flat, &mut seq, None);
        let mut sel = Sel::at(2, Stamp::of(&t.scrollback, &flat));
        sel.anchor = Some(0);
        sel.obj = Some(1);
        t.resize_selected(4, 4, &mut flat, &mut seq, Some(&mut sel));
        assert_eq!(t.grid.dims(), (4, 4));
        assert_eq!(sel.obj, None, "a restarted cursor carries no run of the row it left");
        assert_eq!(t.grid.cursor().0, 3, "premise: the prompt is still the last row");
        assert_eq!(
            t.scrollback.rows_scrolled(),
            2,
            "premise: the reflow dropped the a line's two rows"
        );
        t.apply(scrolled(&t, vec![true, false], vec![vec![cs('a'); 4], vec![cs('a'); 4]]));
        refresh(&t.scrollback, Some(4), &mut flat, &mut seq, Some(&mut sel));
        assert_eq!(flat.len(), 1 + 4, "the a line is one history row");
        let prompt = FlatRow {
            block: GRID_BLOCK,
            item: 3,
            row: usize::MAX,
        };
        assert_eq!(flat.get(&t.scrollback, sel.cursor).unwrap(), prompt, "the cursor stays on the prompt");
        assert_eq!(
            sel.anchor.map(|a| flat.get(&t.scrollback, a).unwrap()),
            Some(prompt),
            "so does the anchor that was on grid row 0"
        );
    }

    #[test]
    fn a_height_only_resize_keeps_a_grid_selection_on_its_text() {
        // Only a width change re-cuts the lines: a taller or shorter tile
        // keeps each row's text, the window sliding to keep the cursor row,
        // so an end on a row the window still shows stays on its text.
        use crate::select::{refresh, FlatRow, Sel, Stamp, GRID_BLOCK};
        let cs = |ch: char| Cell {
            ch,
            fg: 0xFFFFFF,
            bg: 0,
            attrs: 0,
            span: 0,
        };
        let row = |item: usize| FlatRow {
            block: GRID_BLOCK,
            item,
            row: usize::MAX,
        };
        let mut t = daylight_tile(8, 4);
        t.apply(Record::CellDiff {
            changed: vec![(0, 0, cs('a')), (1, 0, cs('b')), (2, 0, cs('c')), (3, 0, cs('d'))],
            cursor: (3, 1, true),
            wrapped: vec![false; 4],
            top_continues: false,
        });
        let (mut flat, mut seq) = (Rows::default(), u64::MAX);
        refresh(&t.scrollback, Some(4), &mut flat, &mut seq, None);
        let mut sel = Sel::at(1, Stamp::of(&t.scrollback, &flat));
        t.resize_selected(8, 6, &mut flat, &mut seq, Some(&mut sel));
        assert_eq!(t.grid.cursor().0, 3, "premise: a taller grid keeps its rows where they were");
        assert_eq!(flat.get(&t.scrollback, sel.cursor).unwrap(), row(1), "a taller tile keeps the cursor on b");
        sel.anchor = Some(0);
        assert_eq!(sel.anchor.map(|a| flat.get(&t.scrollback, a).unwrap()), Some(row(0)), "premise: the anchor is on a");
        t.resize_selected(8, 3, &mut flat, &mut seq, Some(&mut sel));
        assert_eq!(t.grid.cursor().0, 2, "premise: a shorter one slides a off the top");
        assert_eq!(flat.get(&t.scrollback, sel.cursor).unwrap(), row(0), "and b, now its first row, keeps the cursor");
        assert_eq!(
            sel.anchor.map(|a| flat.get(&t.scrollback, a).unwrap()),
            Some(row(2)),
            "the anchor on a, slid past, starts again at the prompt"
        );
        // With the cursor at the top, a shorter window cuts rows off below:
        // an end on one of them has lost its text and starts at the prompt.
        let mut t = daylight_tile(8, 4);
        t.apply(Record::CellDiff {
            changed: vec![(0, 0, cs('a')), (1, 0, cs('b')), (2, 0, cs('c')), (3, 0, cs('d'))],
            cursor: (0, 1, true),
            wrapped: vec![false; 4],
            top_continues: false,
        });
        let (mut flat, mut seq) = (Rows::default(), u64::MAX);
        refresh(&t.scrollback, Some(4), &mut flat, &mut seq, None);
        let mut sel = Sel::at(3, Stamp::of(&t.scrollback, &flat));
        sel.anchor = Some(2);
        t.resize_selected(8, 2, &mut flat, &mut seq, Some(&mut sel));
        assert_eq!(t.scrollback.rows_scrolled(), 0, "premise: nothing slid off the top");
        assert_eq!(flat.get(&t.scrollback, sel.cursor).unwrap(), row(0), "d was cut off below: the cursor is on the prompt");
        assert_eq!(
            sel.anchor.map(|a| flat.get(&t.scrollback, a).unwrap()),
            Some(row(0)),
            "so was c, the first row past the window"
        );
    }

    #[test]
    fn a_resize_the_producer_coalesced_away_is_settled_by_its_repaint() {
        // The mirror reflows every resize; the producer applies only the last
        // one it finds pending. Shrunk and grown back before it looked, it
        // sheds nothing, and its repaint of the whole grid -- announced by
        // the ack -- settles the rows the mirror dropped: each end moves to
        // where the repaint puts its row, and the next real scroll counts.
        use crate::select::{FlatRow, Sel, Stamp, GRID_BLOCK};
        let cs = |ch: char| Cell {
            ch,
            fg: 0xFFFFFF,
            bg: 0,
            attrs: 0,
            span: 0,
        };
        // `lines` one character each down column 0 of an 8x6 grid, the rest
        // blank, and the cursor on row `crow`.
        let full = |lines: &str, crow: u16| -> Record {
            let chars: Vec<char> = lines.chars().collect();
            let changed = (0..6u16)
                .flat_map(|r| (0..8u16).map(move |c| (r, c)))
                .map(|(r, c)| {
                    let ch = if c == 0 { chars.get(r as usize).copied().unwrap_or(' ') } else { ' ' };
                    (r, c, cs(ch))
                })
                .collect();
            Record::CellDiff {
                changed,
                cursor: (crow, 1, true),
                wrapped: vec![false; 6],
                top_continues: false,
            }
        };
        let row = |item: usize| FlatRow {
            block: GRID_BLOCK,
            item,
            row: usize::MAX,
        };
        // a, b, c, the prompt d on row 3, and two blank rows below it: the
        // prompt is not the grid's last row, so no clamp can land on it.
        let mut t = daylight_tile(8, 6);
        t.apply(full("abcd", 3));
        let (mut flat, mut seq) = (Rows::default(), u64::MAX);
        t.refresh_selected(&mut flat, &mut seq, None);
        let mut sel = Sel::at(3, Stamp::of(&t.scrollback, &flat));
        sel.anchor = Some(2);
        t.resize_selected(8, 2, &mut flat, &mut seq, Some(&mut sel));
        t.resize_selected(8, 6, &mut flat, &mut seq, Some(&mut sel));
        assert_eq!(t.scrollback.rows_scrolled(), 2, "premise: the mirror dropped two rows");
        assert_eq!(t.grid.cursor().0, 1, "premise: after the grow the mirror's prompt is row 1");
        assert_eq!(flat.get(&t.scrollback, sel.cursor).unwrap(), row(1), "premise: the selection slid with d");
        assert_eq!(sel.anchor.map(|a| flat.get(&t.scrollback, a).unwrap()), Some(row(0)), "premise: and its anchor with c");
        // An incremental diff in flight is no repaint: nothing settles.
        t.apply(Record::CellDiff {
            changed: vec![(0, 7, cs('x'))],
            cursor: (3, 1, true),
            wrapped: vec![false; 6],
            top_continues: false,
        });
        t.refresh_selected(&mut flat, &mut seq, Some(&mut sel));
        assert_eq!(t.scrollback.rows_scrolled(), 2, "an incremental diff settles nothing");
        assert_eq!(flat.get(&t.scrollback, sel.cursor).unwrap(), row(1), "and moves nothing");
        // The producer applied only the last resize -- no change, no rows --
        // acks it and repaints the whole grid.
        t.apply(Record::Control(Control::WinsizeAck));
        t.apply(full("abcd", 3));
        t.refresh_selected(&mut flat, &mut seq, Some(&mut sel));
        assert_eq!(t.scrollback.rows_scrolled(), 0, "the repaint settled the two");
        assert_eq!(flat.get(&t.scrollback, sel.cursor).unwrap(), row(3), "the selection is on d, where the repaint shows it");
        assert_eq!(
            sel.anchor.map(|a| flat.get(&t.scrollback, a).unwrap()),
            Some(row(2)),
            "and its anchor on c: moved down with its row, not started again at the prompt"
        );
        // The next real scroll: the row, then the repaint that shows it gone.
        t.apply(scrolled(&t, vec![false], vec![vec![cs('a')]]));
        t.apply(full("bcd", 2));
        t.refresh_selected(&mut flat, &mut seq, Some(&mut sel));
        assert_eq!(flat.len(), 1 + 6);
        assert_eq!(flat.get(&t.scrollback, sel.cursor).unwrap(), row(2), "and the next real scroll moves it up one");
        assert_eq!(sel.anchor.map(|a| flat.get(&t.scrollback, a).unwrap()), Some(row(1)));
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

    // As seam_send, with the session's paint after every record: a record
    // stream spans reads, and the selection is brought current between them.
    fn seam_send_each(
        t: &mut Tile,
        out: Vec<Record>,
        flat: &mut Rows,
        seq: &mut u64,
        sel: &mut crate::select::Sel,
    ) {
        for rec in out {
            seam_send(t, vec![rec]);
            t.refresh_selected(flat, seq, Some(&mut *sel));
        }
    }

    // The producer's side of a resize, as kaua-term's apply_resize does it:
    // the vt re-cut, the rows it pushed off the top, the ack, the repaint.
    fn seam_resized(p: &mut kaua_term::Producer, v: &mut vt::Vt, cols: usize, rows: usize) -> Vec<Record> {
        let mut out = Vec::new();
        p.resize(v, cols, rows, &mut |b| out.extend(kaua_term::records(b)));
        out
    }

    // A seam tile of `cols` x `rows` showing `bytes`, and a Normal-mode
    // selection on the grid's cursor row. The vt is born in the tile's
    // palette, as a kaua-term is in its host's: the reflow's padding is the
    // default ink, so both sides must mean the same ink by it.
    fn seam_selected(
        cols: usize,
        rows: usize,
        bytes: &[u8],
    ) -> (Tile, kaua_term::Producer, vt::Vt, Rows, u64, crate::select::Sel) {
        let mut v = vt::Vt::with_palette(cols, rows, libhalcyon::theme::daylight_palette());
        v.set_capture_events(true);
        let mut p = kaua_term::Producer::new(&v);
        let mut t = Tile::new(cols, rows, libhalcyon::theme::daylight_palette());
        seam_step(&mut t, &mut p, &mut v, bytes);
        let (mut flat, mut seq) = (Rows::default(), u64::MAX);
        t.refresh_selected(&mut flat, &mut seq, None);
        let at = crate::select::Stamp::of(&t.scrollback, &flat);
        let sel = crate::select::Sel::at(flat.len() - rows + t.grid.cursor().0, at);
        (t, p, v, flat, seq, sel)
    }

    fn grid_row(item: usize) -> crate::select::FlatRow {
        crate::select::FlatRow {
            block: crate::select::GRID_BLOCK,
            item,
            row: usize::MAX,
        }
    }

    #[test]
    fn a_narrowing_drag_the_producer_coalesced_ends_on_the_prompt() {
        // Rows cut at other widths are no distance: the mirror counts six rows
        // at four and two columns, the producer's single re-cut from eight
        // columns sheds nine at two, and the grids come out the same. A count
        // delta of three would put the selection on output three rows above
        // the prompt; the re-cut holds the grid rows until the producer's
        // repaint, which starts them on its prompt.
        let (mut t, mut p, mut v, mut flat, mut seq, mut sel) =
            seam_selected(8, 4, b"aaaaaaaa\r\nbbbbbbbb\r\ncccccccc\r\n$");
        assert_eq!(flat.get(&t.scrollback, sel.cursor).unwrap(), grid_row(3), "premise: the selection is on the prompt");
        t.resize_selected(4, 4, &mut flat, &mut seq, Some(&mut sel));
        t.resize_selected(2, 4, &mut flat, &mut seq, Some(&mut sel));
        assert_eq!(
            t.scrollback.rows_scrolled(),
            6,
            "premise: the mirror dropped three rows at four columns and three at two"
        );
        assert_eq!(flat.get(&t.scrollback, sel.cursor).unwrap(), grid_row(3), "premise: each re-cut started the cursor on the prompt");
        // The producer finds only the last resize pending and re-cuts once.
        seam_send(&mut t, seam_resized(&mut p, &mut v, 2, 4));
        t.refresh_selected(&mut flat, &mut seq, Some(&mut sel));
        assert_eq!(t.scrollback.rows_scrolled(), 9, "premise: the producer's cut shed nine rows");
        assert_eq!(t.scrollback.rewraps() % 2, 0, "premise: its repaint settled the re-cut");
        assert_eq!(t.grid.cursor().0, 3, "premise: the repaint's prompt is row 3");
        assert_eq!(flat.get(&t.scrollback, sel.cursor).unwrap(), grid_row(3), "the cursor is on the prompt the repaint shows");
    }

    #[test]
    fn a_reply_to_a_resize_the_grid_moved_past_reopens_the_re_cut() {
        // Narrowed, widened and narrowed again before any reply: the reply to
        // the first narrow comes at the grid's dims and settles, but the
        // producer still has two resizes to apply. Its reply at the wide
        // width reopens the re-cut, so what it scrolls off at eight columns
        // (the c line, two rows here, counts one) and what its last narrow
        // sheds move no grid end; its last reply starts them on its prompt.
        let (mut t, mut p, mut v, mut flat, mut seq, mut sel) =
            seam_selected(8, 4, b"aaaaaaaa\r\nbbbbbbbb\r\ncccccccc\r\n$");
        t.resize_selected(4, 4, &mut flat, &mut seq, Some(&mut sel));
        t.resize_selected(8, 4, &mut flat, &mut seq, Some(&mut sel));
        t.resize_selected(4, 4, &mut flat, &mut seq, Some(&mut sel));
        // The producer applies each resize as it comes, and prints two lines
        // while it is at eight columns.
        let narrow = seam_resized(&mut p, &mut v, 4, 4);
        let wide = seam_resized(&mut p, &mut v, 8, 4);
        let mut output = Vec::new();
        p.feed(&mut v, b"\r\nyyyyyyyy\r\nzzzzzzzz\r\n$", &mut output);
        let narrow_again = seam_resized(&mut p, &mut v, 4, 4);
        seam_send(&mut t, narrow);
        t.refresh_selected(&mut flat, &mut seq, Some(&mut sel));
        assert_eq!(t.scrollback.rewraps() % 2, 0, "premise: the first reply, at the grid's dims, settled");
        assert_eq!(flat.get(&t.scrollback, sel.cursor).unwrap(), grid_row(3), "premise: the cursor is on the prompt that reply shows");
        seam_send(&mut t, wide);
        t.refresh_selected(&mut flat, &mut seq, Some(&mut sel));
        assert_eq!(t.scrollback.rewraps() % 2, 1, "the reply at the wide width reopened the re-cut");
        seam_send(&mut t, output);
        seam_send(&mut t, narrow_again);
        t.refresh_selected(&mut flat, &mut seq, Some(&mut sel));
        assert_eq!(
            t.scrollback.rows_scrolled(),
            7,
            "premise: three rows from the first narrow, two scrolled at eight columns, two shed by the last"
        );
        assert_eq!(t.scrollback.rewraps() % 2, 0, "premise: the last reply settled the re-cut");
        assert_eq!(t.grid.cursor().0, 3, "premise: the last reply's prompt is row 3");
        assert_eq!(flat.get(&t.scrollback, sel.cursor).unwrap(), grid_row(3), "the cursor is on the prompt, not on a row counted at eight columns");
    }

    #[test]
    fn narrowed_and_widened_back_the_selection_ends_on_the_prompt() {
        // Back at the width it started from, the producer applies nothing and
        // repaints the line the mirror's two re-cuts shortened by a row: the
        // row the mirror dropped is no row of the repaint's, and moving the
        // selection down by it would leave it on a blank row below the prompt.
        let (mut t, mut p, mut v, mut flat, mut seq, mut sel) = seam_selected(8, 4, b"aaaaaaaa\r\n$");
        assert_eq!(flat.get(&t.scrollback, sel.cursor).unwrap(), grid_row(1), "premise: the selection is on the prompt");
        t.resize_selected(2, 4, &mut flat, &mut seq, Some(&mut sel));
        assert_eq!(t.scrollback.rows_scrolled(), 1, "premise: the narrow re-cut dropped a row");
        t.resize_selected(8, 4, &mut flat, &mut seq, Some(&mut sel));
        seam_send_each(&mut t, seam_resized(&mut p, &mut v, 8, 4), &mut flat, &mut seq, &mut sel);
        assert_eq!(t.scrollback.rows_scrolled(), 0, "premise: the repaint settled the row");
        assert_eq!(t.grid.cursor().0, 1, "premise: the repaint's prompt is row 1");
        assert_eq!(flat.get(&t.scrollback, sel.cursor).unwrap(), grid_row(1), "the cursor is on the prompt, not the blank row below it");
    }

    #[test]
    fn output_in_flight_across_a_width_change_ends_on_the_new_prompt() {
        // No coalescing: the producer printed four lines before the resize
        // reached it. They left its grid at eight columns, the mirror's guess
        // at four: inside the re-cut the grid rows keep their places whatever
        // the count does, and the repaint starts them on its prompt.
        let (mut t, mut p, mut v, mut flat, mut seq, mut sel) =
            seam_selected(8, 4, b"xxxxxxxx\r\nyyyyyyyy\r\nzzzzzzzz\r\n$");
        let mut in_flight = Vec::new();
        p.feed(&mut v, b"\r\nwwwwwwww\r\nvvvvvvvv\r\nuuuuuuuu\r\n$", &mut in_flight);
        t.resize_selected(4, 4, &mut flat, &mut seq, Some(&mut sel));
        assert_eq!(t.scrollback.rows_scrolled(), 3, "premise: the mirror's re-cut dropped three rows");
        seam_send_each(&mut t, in_flight, &mut flat, &mut seq, &mut sel);
        assert_eq!(
            t.scrollback.rows_scrolled(),
            4,
            "premise: the four rows in flight count one past the mirror's three"
        );
        assert_eq!(flat.get(&t.scrollback, sel.cursor).unwrap(), grid_row(3), "inside the re-cut the cursor keeps its grid row");
        seam_send_each(&mut t, seam_resized(&mut p, &mut v, 4, 4), &mut flat, &mut seq, &mut sel);
        assert_eq!(t.grid.cursor().0, 3, "premise: the repaint's prompt is row 3");
        assert_eq!(flat.get(&t.scrollback, sel.cursor).unwrap(), grid_row(3), "the cursor is on the new prompt");
    }

    #[test]
    fn a_width_change_while_the_mirror_is_behind_ends_on_the_repaints_cursor_row() {
        // The producer had moved its cursor up (the diff still in flight) when
        // the resize reached it: its window keeps the top rows and cuts the rest
        // off below, where the mirror's, its cursor still on the prompt, slid
        // three rows past. Held in place until the repaint, the cursor then
        // starts on the repaint's cursor row -- not on the row it held, nor on
        // that row moved down by the three rows the producer kept.
        let (mut t, mut p, mut v, mut flat, mut seq, mut sel) =
            seam_selected(8, 4, b"xxxxxxxx\r\nyyyyyyyy\r\nzzzzzzzz\r\n$");
        let mut in_flight = Vec::new();
        p.feed(&mut v, b"\x1b[2;1H", &mut in_flight);
        t.resize_selected(4, 4, &mut flat, &mut seq, Some(&mut sel));
        assert_eq!(t.scrollback.rows_scrolled(), 3, "premise: the mirror's re-cut slid three rows past");
        seam_send_each(&mut t, in_flight, &mut flat, &mut seq, &mut sel);
        seam_send_each(&mut t, seam_resized(&mut p, &mut v, 4, 4), &mut flat, &mut seq, &mut sel);
        assert_eq!(t.scrollback.rows_scrolled(), 0, "premise: the producer's window slid past nothing");
        assert_eq!(t.grid.cursor().0, 2, "premise: the repaint's cursor is on y's first row");
        assert_eq!(flat.get(&t.scrollback, sel.cursor).unwrap(), grid_row(2), "the cursor is on the repaint's cursor row");
    }

    #[test]
    fn a_row_the_producer_cut_off_below_restarts_at_the_prompt() {
        // The mirror was behind: the producer's cursor had moved to the top, so
        // its shorter window kept a and b and cut c and d off below, where the
        // mirror's (its cursor still on d) slid past a and b. The repaint moves
        // the grid rows down two; d's row is past the grid's last row, so the
        // end on it starts again at the prompt, not on b.
        let (mut t, mut p, mut v, mut flat, mut seq, mut sel) = seam_selected(8, 4, b"a\r\nb\r\nc\r\nd");
        let mut in_flight = Vec::new();
        p.feed(&mut v, b"\x1b[H", &mut in_flight);
        t.resize_selected(8, 2, &mut flat, &mut seq, Some(&mut sel));
        assert_eq!(t.scrollback.rows_scrolled(), 2, "premise: the mirror slid past a and b");
        assert_eq!(flat.get(&t.scrollback, sel.cursor).unwrap(), grid_row(1), "premise: the cursor slid with d");
        seam_send_each(&mut t, in_flight, &mut flat, &mut seq, &mut sel);
        // The prompt the repaint restarts the cursor on is row 0, where wrong
        // paths land too: the cursor must still be on d before the repaint.
        assert_eq!(flat.get(&t.scrollback, sel.cursor).unwrap(), grid_row(1), "the diff in flight moved no row: the cursor is still on d");
        seam_send_each(&mut t, seam_resized(&mut p, &mut v, 8, 2), &mut flat, &mut seq, &mut sel);
        assert_eq!(t.scrollback.rows_scrolled(), 0, "premise: the producer dropped nothing");
        assert_eq!(t.grid.cursor().0, 0, "premise: the repaint's cursor is on a");
        assert_eq!(flat.get(&t.scrollback, sel.cursor).unwrap(), grid_row(0), "d is gone: the cursor is on the prompt");
    }

    #[test]
    fn a_height_change_inside_an_open_re_cut_slides_the_grid_ends_with_their_rows() {
        // The re-cut holds the grid rows against the count, not against the
        // mirror's own reflow: a shorter tile before the repaint still slides
        // an end with its row, and starts one on a row it slid past again at
        // the prompt.
        let mut t = daylight_tile(8, 6);
        t.apply(whole_grid(
            8,
            &[("a", false), ("b", false), ("c", false), ("d", false), ("e", false), ("$", false)],
            (5, 1),
            false,
        ));
        let (mut flat, mut seq) = (Rows::default(), u64::MAX);
        t.refresh_selected(&mut flat, &mut seq, None);
        let mut sel = crate::select::Sel::at(5, crate::select::Stamp::of(&t.scrollback, &flat));
        t.resize_selected(4, 6, &mut flat, &mut seq, Some(&mut sel));
        assert_eq!(t.scrollback.rewraps() % 2, 1, "premise: the re-cut is unsettled");
        sel.cursor = 4;
        sel.anchor = Some(0);
        assert_eq!(flat.get(&t.scrollback, sel.cursor).unwrap(), grid_row(4), "premise: the cursor is on e");
        assert_eq!(flat.get(&t.scrollback, 0).unwrap(), grid_row(0), "premise: the anchor is on a");
        t.resize_selected(4, 3, &mut flat, &mut seq, Some(&mut sel));
        assert_eq!(t.scrollback.rows_scrolled(), 3, "premise: the shorter window slid past a, b and c");
        assert_eq!(flat.get(&t.scrollback, sel.cursor).unwrap(), grid_row(1), "the cursor slid with e");
        assert_eq!(t.grid.cursor().0, 2, "premise: the prompt is row 2");
        assert_eq!(flat.get(&t.scrollback, sel.anchor.expect("the anchor stays")).unwrap(), grid_row(2), "the anchor on a starts again at the prompt");
    }

    // What a selection end is on: its grid row's text, or its history row's.
    fn end_text(t: &Tile, flat: &Rows, i: usize) -> String {
        let fr = flat.get(&t.scrollback, i).unwrap();
        if fr.block == crate::select::GRID_BLOCK {
            t.screen_row(fr.item).iter().map(|c| c.ch).collect::<String>().trim_end().into()
        } else {
            String::from(crate::select::row_text(&t.scrollback, fr).trim_end())
        }
    }

    // A seam tile of eight columns showing `bytes`, the cursor on grid row
    // `on`; the producer prints `more`, and only the rows it scrolled off
    // reach the tile (the repaint is in the next read, returned).
    fn rows_ahead_of_their_repaint(
        rows: usize,
        bytes: &[u8],
        more: &[u8],
        on: usize,
    ) -> (Tile, kaua_term::Producer, vt::Vt, Rows, u64, crate::select::Sel, Vec<Record>) {
        let (mut t, mut p, mut v, mut flat, mut seq, mut sel) = seam_selected(8, rows, bytes);
        sel.cursor = flat.len() - rows + on;
        let mut out = Vec::new();
        p.feed(&mut v, more, &mut out);
        let at = out
            .iter()
            .position(|r| matches!(r, Record::CellDiff { .. }))
            .expect("premise: the producer repaints");
        let repaint = out.split_off(at);
        assert!(
            out.iter().any(|r| matches!(r, Record::ScrollOff { .. })),
            "premise: the rows come ahead of the repaint"
        );
        seam_send_each(&mut t, out, &mut flat, &mut seq, &mut sel);
        (t, p, v, flat, seq, sel, repaint)
    }

    #[test]
    fn a_shrink_before_the_repaint_counts_the_rows_that_arrived_once() {
        // a and b arrived; their repaint had not when the tile shrank, so the
        // reflow dropped a, which is here already. The producer's repaint at
        // its old height lands and is painted, then its reply, which scrolls
        // c off. Counted again, a would stand in for c: nothing would move at
        // the reply and the cursor would sit on d.
        let (mut t, mut p, mut v, mut flat, mut seq, mut sel, repaint) =
            rows_ahead_of_their_repaint(4, b"a\r\nb\r\nc\r\nd", b"\r\ne\r\nf", 2);
        assert_eq!(end_text(&t, &flat, sel.cursor), "c", "premise: before the repaint the cursor is on c");
        t.resize_selected(8, 3, &mut flat, &mut seq, Some(&mut sel));
        assert_eq!(grid_text(&t, 0).trim_end(), "b", "premise: the reflow dropped a");
        assert_eq!(end_text(&t, &flat, sel.cursor), "c", "the cursor slid with c");
        seam_send_each(&mut t, repaint, &mut flat, &mut seq, &mut sel);
        assert_eq!(grid_text(&t, 0).trim_end(), "c", "premise: the old repaint shows c on top");
        assert_eq!(end_text(&t, &flat, sel.cursor), "c", "the old repaint: the cursor is on c");
        seam_send_each(&mut t, seam_resized(&mut p, &mut v, 8, 3), &mut flat, &mut seq, &mut sel);
        assert_eq!(grid_text(&t, 0).trim_end(), "d", "premise: the producer's window slid past c");
        assert_eq!(end_text(&t, &flat, sel.cursor), "c", "the cursor followed c into history");
    }

    #[test]
    fn a_shrink_leaves_an_end_on_a_row_that_arrived_with_its_text() {
        // a and b arrived; their repaint had not when the tile shrank, and the
        // reflow dropped a. Its text is in the history already, and so is an end
        // that was on it.
        let (mut t, _p, _v, mut flat, mut seq, mut sel, _repaint) =
            rows_ahead_of_their_repaint(4, b"a\r\nb\r\nc\r\nd", b"\r\ne\r\nf", 0);
        assert_eq!(end_text(&t, &flat, sel.cursor), "a", "premise: before the repaint the cursor is on a");
        t.resize_selected(8, 3, &mut flat, &mut seq, Some(&mut sel));
        assert_eq!(grid_text(&t, 0).trim_end(), "b", "premise: the reflow dropped a");
        assert_eq!(end_text(&t, &flat, sel.cursor), "a", "the cursor is on a");
        assert!(sel.cursor < flat.hist(), "in the history");
    }

    // A drag shrinks a seam tile from six rows to three, the cursor on the
    // prompt; the producer's reply to the first shrink (five rows) lands
    // between the second and the third, or (`late`) after the third.
    fn shrinks_around_an_older_taller_reply(late: bool) -> (String, u64) {
        let (mut t, mut p, mut v, mut flat, mut seq, mut sel) =
            seam_selected(8, 6, b"m0\r\nm1\r\nm2\r\nm3\r\nm4\r\n$");
        assert_eq!(end_text(&t, &flat, sel.cursor), "$", "premise: the cursor is on the prompt");
        t.resize_selected(8, 5, &mut flat, &mut seq, Some(&mut sel));
        let taller = seam_resized(&mut p, &mut v, 8, 5);
        t.resize_selected(8, 4, &mut flat, &mut seq, Some(&mut sel));
        let reply = seam_resized(&mut p, &mut v, 8, 4);
        let taller = if late {
            Some(taller)
        } else {
            seam_send_each(&mut t, taller, &mut flat, &mut seq, &mut sel);
            None
        };
        t.resize_selected(8, 3, &mut flat, &mut seq, Some(&mut sel));
        let last = seam_resized(&mut p, &mut v, 8, 3);
        if let Some(r) = taller {
            seam_send_each(&mut t, r, &mut flat, &mut seq, &mut sel);
        }
        seam_send_each(&mut t, reply, &mut flat, &mut seq, &mut sel);
        seam_send_each(&mut t, last, &mut flat, &mut seq, &mut sel);
        assert_eq!(grid_text(&t, 2).trim_end(), "$", "premise: the producer keeps the prompt on the last row");
        (end_text(&t, &flat, sel.cursor), t.scrollback.rows_left())
    }

    #[test]
    fn a_shrink_after_an_older_taller_repaint_keeps_the_prompt_end() {
        // That reply names a cursor row below the shorter grid, which reads it
        // on its last row -- the prompt's, as the count places it while the
        // rows the second shrink dropped are on their way -- so the third
        // shrink slides the window from the prompt. Anchored on another row it
        // would cut the prompt off below and restart the cursor above it.
        assert_eq!(
            shrinks_around_an_older_taller_reply(true),
            (String::from("$"), 3),
            "control: the replies trail the drag"
        );
        assert_eq!(
            shrinks_around_an_older_taller_reply(false),
            (String::from("$"), 3),
            "the older reply lands mid-drag"
        );
    }

    #[test]
    fn a_shrink_before_the_repaint_settles_exactly_in_one_read() {
        // The same, with the old repaint and the reply in one read: no paint
        // between them, so a wrong count at the old repaint reaches nothing.
        let (mut t, mut p, mut v, mut flat, mut seq, mut sel, mut repaint) =
            rows_ahead_of_their_repaint(4, b"a\r\nb\r\nc\r\nd", b"\r\ne\r\nf", 2);
        t.resize_selected(8, 3, &mut flat, &mut seq, Some(&mut sel));
        assert_eq!(end_text(&t, &flat, sel.cursor), "c", "premise: the cursor slid with c");
        repaint.extend(seam_resized(&mut p, &mut v, 8, 3));
        seam_send(&mut t, repaint);
        t.refresh_selected(&mut flat, &mut seq, Some(&mut sel));
        assert_eq!(grid_text(&t, 0).trim_end(), "d", "premise: the producer's window slid past c");
        assert_eq!(end_text(&t, &flat, sel.cursor), "c", "the cursor followed c into history");
    }

    #[test]
    fn an_old_repaint_after_a_shrink_moves_the_selection_by_the_rows_it_shows_gone() {
        // The old repaint shows one row gone past what the reflow dropped
        // (b), not two: a was both dropped and among the rows that arrived.
        let (mut t, mut p, mut v, mut flat, mut seq, mut sel, repaint) =
            rows_ahead_of_their_repaint(6, b"a\r\nb\r\nc\r\nd\r\ne\r\nf", b"\r\ng\r\nh", 4);
        assert_eq!(end_text(&t, &flat, sel.cursor), "e", "premise: the cursor is on e");
        t.resize_selected(8, 5, &mut flat, &mut seq, Some(&mut sel));
        assert_eq!(grid_text(&t, 0).trim_end(), "b", "premise: the reflow dropped a");
        assert_eq!(end_text(&t, &flat, sel.cursor), "e", "the cursor slid with e");
        seam_send_each(&mut t, repaint, &mut flat, &mut seq, &mut sel);
        assert_eq!(grid_text(&t, 2).trim_end(), "e", "premise: the old repaint shows e on row 2");
        assert_eq!(end_text(&t, &flat, sel.cursor), "e", "the old repaint: the cursor is still on e");
        seam_send_each(&mut t, seam_resized(&mut p, &mut v, 8, 5), &mut flat, &mut seq, &mut sel);
        assert_eq!(grid_text(&t, 1).trim_end(), "e", "premise: the reply slid past c");
        assert_eq!(end_text(&t, &flat, sel.cursor), "e", "and after the reply");
    }

    #[test]
    fn a_shrink_and_a_grow_back_before_the_repaint_keep_the_selection_on_its_rows() {
        // The drag comes back before the producer sees it: it applies only
        // the last size, its own, and settles nothing it never shed. Counted
        // twice, a and b would push both ends to the first row at the old
        // repaint and the settle would bring them down onto e.
        let (mut t, mut p, mut v, mut flat, mut seq, mut sel, repaint) =
            rows_ahead_of_their_repaint(6, b"a\r\nb\r\nc\r\nd\r\ne\r\n$", b"\r\nf\r\n$", 3);
        sel.anchor = Some(flat.len() - 6 + 2);
        let ends = |t: &Tile, flat: &Rows, sel: &crate::select::Sel| {
            (end_text(t, flat, sel.anchor.expect("the anchor stays")), end_text(t, flat, sel.cursor))
        };
        assert_eq!(ends(&t, &flat, &sel), (String::from("c"), String::from("d")), "premise: c to d");
        t.resize_selected(8, 4, &mut flat, &mut seq, Some(&mut sel));
        assert_eq!(grid_text(&t, 0).trim_end(), "c", "premise: the reflow dropped a and b");
        t.resize_selected(8, 6, &mut flat, &mut seq, Some(&mut sel));
        assert_eq!(ends(&t, &flat, &sel), (String::from("c"), String::from("d")), "premise: the grow moved nothing");
        seam_send_each(&mut t, repaint, &mut flat, &mut seq, &mut sel);
        assert_eq!(ends(&t, &flat, &sel), (String::from("c"), String::from("d")), "the old repaint: still c to d");
        seam_send_each(&mut t, seam_resized(&mut p, &mut v, 8, 6), &mut flat, &mut seq, &mut sel);
        assert_eq!(ends(&t, &flat, &sel), (String::from("c"), String::from("d")), "and after the reply");
    }

    #[test]
    fn a_selection_is_on_its_text_before_the_repaint_and_after_it() {
        // A scroll is two records -- the rows that left, then the repaint that
        // shows them gone -- and the session paints between reads. The screen
        // begins behind the rows that arrived, though the grid still has them:
        // an end that did not move with it would sit on another row's text, and
        // the band and Enter would act on that row.
        let (mut t, mut p, mut v, mut flat, mut seq, mut sel) = seam_selected(8, 4, b"a\r\nb\r\nc\r\n$");
        assert_eq!(flat.get(&t.scrollback, sel.cursor).unwrap(), grid_row(3), "premise: the selection is on the prompt");
        sel.anchor = Some(flat.len() - 4 + 1);
        let mut out = Vec::new();
        p.feed(&mut v, b"\r\nd\r\n$", &mut out);
        let at = out
            .iter()
            .position(|r| matches!(r, Record::CellDiff { .. }))
            .expect("premise: the producer repaints");
        let repaint = out.split_off(at);
        assert!(
            out.iter().any(|r| matches!(r, Record::ScrollOff { .. })),
            "premise: the rows come ahead of the repaint"
        );
        seam_send_each(&mut t, out, &mut flat, &mut seq, &mut sel);
        assert_eq!(flat.get(&t.scrollback, sel.cursor).unwrap(), grid_row(1), "two rows left, and the prompt is the second of the screen");
        assert_eq!(end_text(&t, &flat, sel.cursor), "$");
        assert_eq!(sel.anchor.map(|a| end_text(&t, &flat, a)), Some("b".into()), "and the anchor is on b");
        let ends = (sel.cursor, sel.anchor);
        seam_send_each(&mut t, repaint, &mut flat, &mut seq, &mut sel);
        assert_eq!((sel.cursor, sel.anchor), ends, "the repaint moves none");
        assert_eq!(grid_text(&t, 1).trim_end(), "$", "premise: the repaint moved the prompt up two");
        assert_eq!(flat.get(&t.scrollback, sel.cursor).unwrap(), grid_row(1), "and the cursor with it");
        let anchor = sel.anchor.expect("the anchor stays");
        assert_eq!(
            crate::select::row_text(&t.scrollback, flat.get(&t.scrollback, anchor).unwrap()).trim_end(),
            "b",
            "the anchor followed b into history"
        );
    }

    #[test]
    fn a_resize_on_the_alt_screen_holds_a_selection_made_before_its_reply() {
        // The mirror resized while a TUI ran, and the TUI exited before the
        // resize reached the producer: the main screen came back cut at the
        // old width, and a selection was made on it. The producer then re-cut
        // its main screen, and rows cut at the new width scroll off: counted
        // as a distance they would put the cursor on output above the prompt.
        // The width change opened the re-cut on the alt screen, so the grid
        // ends hold until the reply, which starts them on its prompt.
        let (mut t, mut p, mut v, _, _, _) = seam_selected(8, 4, b"aaaaaaaa\r\nbbbbbbbb\r\ncccccccc\r\n$");
        seam_step(&mut t, &mut p, &mut v, b"\x1b[?1049h");
        assert_eq!(t.mode, ScreenMode::AltScreen, "premise: the TUI's screen is up");
        t.resize(4, 4);
        seam_step(&mut t, &mut p, &mut v, b"\x1b[?1049l");
        assert_eq!(t.mode, ScreenMode::Normal, "premise: the main screen is back");
        assert_eq!(t.scrollback.rewraps() % 2, 1, "the width change on the alt screen opened the re-cut");
        // Normal mode, the cursor moved up off the prompt: a selection that
        // never moved would stay on this row.
        let (mut flat, mut seq) = (Rows::default(), u64::MAX);
        t.refresh_selected(&mut flat, &mut seq, None);
        let at = crate::select::Stamp::of(&t.scrollback, &flat);
        let mut sel = crate::select::Sel::at(flat.len() - 4 + 1, at);
        assert_eq!(flat.get(&t.scrollback, sel.cursor).unwrap(), grid_row(1), "premise: the selection is on grid row 1");
        seam_send_each(&mut t, seam_resized(&mut p, &mut v, 4, 4), &mut flat, &mut seq, &mut sel);
        assert_eq!(t.scrollback.rows_scrolled(), 3, "premise: the producer's re-cut shed three rows");
        assert_eq!(t.scrollback.rewraps() % 2, 0, "premise: its repaint settled the re-cut");
        assert_eq!(t.grid.cursor().0, 3, "premise: the repaint's prompt is row 3");
        assert_eq!(
            flat.get(&t.scrollback, sel.cursor).unwrap(),
            grid_row(3),
            "the cursor is on the prompt, not on a row counted at the new width"
        );
    }

    #[test]
    fn inside_an_open_re_cut_a_run_goes_when_the_grid_moves_under_it() {
        // A held end keeps its grid row, but its run key names columns of the
        // line the grid showed there: once the grid has moved, the row under
        // the key is another line, cut at another width.
        let mut t = daylight_tile(8, 6);
        t.apply(whole_grid(
            8,
            &[("a", false), ("b", false), ("c", false), ("d", false), ("e", false), ("$", false)],
            (5, 1),
            false,
        ));
        let (mut flat, mut seq) = (Rows::default(), u64::MAX);
        t.refresh_selected(&mut flat, &mut seq, None);
        let mut sel = crate::select::Sel::at(5, crate::select::Stamp::of(&t.scrollback, &flat));
        t.resize_selected(4, 6, &mut flat, &mut seq, Some(&mut sel));
        assert_eq!(t.scrollback.rewraps() % 2, 1, "premise: the re-cut is unsettled");
        sel.cursor = 4;
        sel.obj = Some(1);
        // Output in flight at the old width: its row arrives, then its repaint.
        t.apply(scrolled(&t, vec![false], vec![vec![Cell {
                ch: 'a',
                fg: 0,
                bg: 0,
                attrs: 0,
                span: 0,
            }]]));
        t.refresh_selected(&mut flat, &mut seq, Some(&mut sel));
        assert_eq!(flat.get(&t.scrollback, sel.cursor).unwrap(), grid_row(4), "premise: the held cursor keeps its row");
        assert_eq!(sel.obj, Some(1), "the grid has not moved: the run is still under the key");
        t.apply(whole_grid(
            8,
            &[("b", false), ("c", false), ("d", false), ("e", false), ("$", false), ("", false)],
            (4, 1),
            false,
        ));
        t.refresh_selected(&mut flat, &mut seq, Some(&mut sel));
        assert_eq!(flat.get(&t.scrollback, sel.cursor).unwrap(), grid_row(4), "the held cursor still keeps its row");
        assert_eq!(sel.obj, None, "but the grid moved under it, and its run went");
    }

    #[test]
    fn inside_an_open_re_cut_a_run_goes_at_a_repaint_that_moves_no_count() {
        // The rows a narrowing dropped arrive cut at the old width and take
        // back the shed, so no count moves; the repaint after them still
        // writes the old width's cells over the rows the re-cut holds.
        let mut t = daylight_tile(8, 4);
        t.apply(whole_grid(
            8,
            &[("aaaaaaaa", false), ("bbbbbbbb", false), ("cccccccc", false), ("$", false)],
            (3, 1),
            false,
        ));
        let (mut flat, mut seq) = (Rows::default(), u64::MAX);
        t.refresh_selected(&mut flat, &mut seq, None);
        let mut sel = crate::select::Sel::at(3, crate::select::Stamp::of(&t.scrollback, &flat));
        t.resize_selected(4, 4, &mut flat, &mut seq, Some(&mut sel));
        assert_eq!(t.scrollback.rewraps() % 2, 1, "premise: the re-cut is unsettled");
        let left = t.scrollback.rows_left();
        assert_eq!(left, 3, "premise: the re-cut dropped three rows off the top");
        sel.cursor = flat.len() - 4;
        sel.obj = Some(1);
        let row8 = |s: &str| {
            s.chars()
                .map(|ch| Cell {
                    ch,
                    fg: 0,
                    bg: 0,
                    attrs: 0,
                    span: 0,
                })
                .collect::<Vec<_>>()
        };
        t.apply(scrolled(&t, vec![false, false], vec![row8("aaaaaaaa"), row8("bbbbbbbb")]));
        t.refresh_selected(&mut flat, &mut seq, Some(&mut sel));
        assert_eq!(sel.obj, Some(1), "no repaint yet: the run is still under the key");
        t.apply(whole_grid(
            8,
            &[("cccccccc", false), ("$", false), ("", false), ("", false)],
            (1, 1),
            false,
        ));
        assert_eq!(t.scrollback.rows_left(), left, "premise: the repaint moved no count");
        t.refresh_selected(&mut flat, &mut seq, Some(&mut sel));
        assert_eq!(flat.get(&t.scrollback, sel.cursor).unwrap(), grid_row(0), "the held cursor keeps its row");
        assert_eq!(sel.obj, None, "but the repaint wrote other cells under it, and its run went");
    }

    #[test]
    fn inside_an_open_re_cut_a_run_goes_at_a_repaint_with_no_rows() {
        // A program rewrites a row in place at the old width: nothing
        // arrives, and only the repaint says the grid moved under the key.
        let mut t = daylight_tile(8, 6);
        t.apply(whole_grid(
            8,
            &[("a", false), ("b", false), ("c", false), ("d", false), ("e", false), ("$", false)],
            (5, 1),
            false,
        ));
        let (mut flat, mut seq) = (Rows::default(), u64::MAX);
        t.refresh_selected(&mut flat, &mut seq, None);
        let mut sel = crate::select::Sel::at(5, crate::select::Stamp::of(&t.scrollback, &flat));
        t.resize_selected(4, 6, &mut flat, &mut seq, Some(&mut sel));
        assert_eq!(t.scrollback.rewraps() % 2, 1, "premise: the re-cut is unsettled");
        sel.cursor = 3;
        sel.obj = Some(1);
        t.apply(whole_grid(
            8,
            &[("a", false), ("b", false), ("c", false), ("x", false), ("e", false), ("$", false)],
            (5, 1),
            false,
        ));
        t.refresh_selected(&mut flat, &mut seq, Some(&mut sel));
        assert_eq!(flat.get(&t.scrollback, sel.cursor).unwrap(), grid_row(3), "the held cursor keeps its row");
        assert_eq!(sel.obj, None, "the repaint moved no count, and the run went");
    }

    #[test]
    fn esc_is_the_apps_until_the_normal_screen_is_repainted() {
        // A full-screen app exits: the mode flip is a record of its own, and
        // the main screen's repaint can be reads behind it. Until it lands
        // the grid shows the app's last frame, and Esc is still the app's.
        let (mut t, mut p, mut v, _, _, _) = seam_selected(8, 4, b"a\r\n$");
        assert!(t.normal_screen_shown(), "premise: the normal screen shows");
        assert!(t.modal_key(false, 0x1b, 1), "premise: Esc enters Normal mode");
        seam_step(&mut t, &mut p, &mut v, b"\x1b[?1049h");
        assert!(!t.normal_screen_shown(), "premise: the app's screen is up");
        assert!(!t.modal_key(false, 0x1b, 1), "the app's screen: Esc is the app's");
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
        assert!(!t.modal_key(false, 0x1b, 1), "Esc is still the app's");
        seam_send(&mut t, repaint);
        assert!(t.normal_screen_shown(), "the repaint landed: the normal screen shows");
        assert!(t.modal_key(false, 0x1b, 1), "Esc enters Normal mode again");
    }

    #[test]
    fn the_modal_gate_takes_a_press_in_normal_mode_and_the_esc_that_enters_it() {
        // On the normal screen Normal mode keeps every key, pressed or
        // repeated; in Insert only Esc's press goes to the transcript, and a
        // release never does.
        let t = daylight_tile(8, 4);
        assert!(t.normal_screen_shown(), "premise: the normal screen shows");
        let k = u32::from('k');
        assert!(t.modal_key(true, k, 1), "Normal mode keeps a key");
        assert!(t.modal_key(true, k, 2), "and its repeat");
        assert!(t.modal_key(true, 0x1b, 1), "and Esc");
        assert!(t.modal_key(false, 0x1b, 1), "Esc enters Normal mode");
        assert!(!t.modal_key(false, 0x1b, 2), "Insert: an Esc repeat is the program's");
        assert!(!t.modal_key(false, k, 1), "Insert: a key is the program's");
        assert!(!t.modal_key(true, k, 0), "a release never reaches Normal mode");
        assert!(!t.modal_key(false, 0x1b, 0), "nor does Esc's");
    }

    // A seam tile of eight columns and six rows showing the shell's `bytes`,
    // its prompt on the last row; a full-screen app ran with its cursor on
    // its own last row, then exited. The mode flip is applied; the main
    // screen's repaint, the next read, is returned.
    fn app_exit_before_its_repaint(bytes: &[u8]) -> (Tile, kaua_term::Producer, vt::Vt, Vec<Record>) {
        let (mut t, mut p, mut v, _, _, _) = seam_selected(8, 6, bytes);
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
        // real ones, and a selection made between the repaint and the reply
        // would stay three rows off its text. Cropped, as the alt screen is,
        // nothing is counted until the reply's rows arrive.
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
        let (mut flat, mut seq) = (Rows::default(), u64::MAX);
        t.refresh_selected(&mut flat, &mut seq, None);
        let mut sel = crate::select::Sel::at(flat.len() - 3, crate::select::Stamp::of(&t.scrollback, &flat));
        assert_eq!(end_text(&t, &flat, sel.cursor), "m0", "premise: the selection is on m0");
        seam_send_each(&mut t, seam_resized(&mut p, &mut v, 8, 3), &mut flat, &mut seq, &mut sel);
        assert_eq!(grid_text(&t, 0).trim_end(), "m3", "premise: the producer's window slid past m0, m1 and m2");
        assert_eq!(end_text(&t, &flat, sel.cursor), "m0", "the cursor followed m0 into history");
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
        let pending = t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0, None);
        assert_eq!(pending, 6 * ch, "the app's frame paints as the mono grid alone");
        seam_send(&mut t, repaint);
        let shown = t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0, None);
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
        t.render(&mut cart, w, h, &mut gs, &s, &mut 0, None);
        assert!(
            matches!(cart.ops.first(), Some(Op::Clear { color }) if *color == s.theme.terminal.bg),
            "the app's frame keeps terminal_bg"
        );
        t.apply(diff('$'));
        t.render(&mut cart, w, h, &mut gs, &s, &mut 0, None);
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
        let (mut t, mut p, mut v, _, _, _) = seam_selected(cols, 6, bytes);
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
            let content = t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0, None);
            (content, cart_fingerprint(&cart))
        };
        // Narrow letters, and wide enough that joining the rows changes the paint (asserted below).
        let bytes = b"h0\r\nh1\r\nh2\r\niiiiiiiiiiiiiiiiiiii\r\nm1\r\n$ ";
        let typed = b"h0\r\nh1\r\nh2\r\niiiiiiiiiiiiiiiiiiii\r\nm1\r\n$ vi";
        let (mut before, _, _, _, _, _) = seam_selected(16, 6, typed);
        assert!(before.grid.wrapped().iter().any(|&w| w), "premise: the shell's screen holds a soft-wrapped row");
        let shown = paint_of(&mut before);
        // The same frame repainted without its wrap flags, as the alt screen's would say.
        let (mut split, _, _, _, _, _) = seam_selected(16, 6, typed);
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
        t.render(&mut cart, w, h, &mut gs, &s, &mut 0, None);
        assert!(
            matches!(cart.ops.first(), Some(Op::Clear { color }) if *color == s.ground),
            "the shell's frame keeps the sheet's ground"
        );
        t.apply(diff(' '));
        t.render(&mut cart, w, h, &mut gs, &s, &mut 0, None);
        assert!(
            matches!(cart.ops.first(), Some(Op::Clear { color }) if *color == s.theme.terminal.bg),
            "control: the app's paint sits on terminal_bg"
        );
    }

    #[test]
    fn a_settle_that_moves_no_row_still_restarts_the_grid_ends() {
        // A widening sheds nothing, so its reply carries no rows, and its
        // settle moves no count: only the re-cut's own change makes the list
        // re-read, and a cursor moved inside the open re-cut starts on the
        // repaint's prompt.
        let (mut t, mut p, mut v, mut flat, mut seq, mut sel) = seam_selected(4, 4, b"aaaaaaaa\r\n$");
        assert_eq!(t.grid.cursor().0, 2, "premise: the a line takes two rows at four columns");
        t.resize_selected(8, 4, &mut flat, &mut seq, Some(&mut sel));
        assert_eq!(t.scrollback.rewraps() % 2, 1, "premise: the widening opened a re-cut");
        sel.cursor = flat.len() - 4;
        let reply = seam_resized(&mut p, &mut v, 8, 4);
        assert!(
            !reply.iter().any(|r| matches!(r, Record::ScrollOff { .. })),
            "premise: the widening sheds nothing"
        );
        seam_send_each(&mut t, reply, &mut flat, &mut seq, &mut sel);
        assert_eq!(t.scrollback.rows_left(), 0, "premise: no row left the grid");
        assert_eq!(t.scrollback.rewraps() % 2, 0, "premise: the repaint settled the re-cut");
        assert_eq!(t.grid.cursor().0, 1, "premise: the repaint's prompt is row 1");
        assert_eq!(
            flat.get(&t.scrollback, sel.cursor).unwrap(),
            grid_row(1),
            "the cursor starts on the prompt, not on the row it was moved to"
        );
    }

    #[test]
    fn rows_of_a_reply_the_grid_moved_past_open_the_re_cut_again() {
        // Narrowed, widened, narrowed and widened again before any reply; the
        // producer applies each. Its reply to the first widen settles at the
        // grid's dims, early. Its next narrow sheds rows four columns wide,
        // and a paint can fall between those rows and the repaint behind them
        // (a whole-grid diff spans many reads). Four columns wide they are no
        // rows of this grid, so none is counted into history, on the c line,
        // where no report restarts it: they open the re-cut again, which starts
        // the cursor on the prompt, and so does the last reply.
        let (mut t, mut p, mut v, mut flat, mut seq, mut sel) =
            seam_selected(8, 4, b"aaaaaaaa\r\nbbbbbbbb\r\ncccccccc\r\n$");
        for (cols, rows) in [(4, 4), (8, 4), (4, 4), (8, 4)] {
            t.resize_selected(cols, rows, &mut flat, &mut seq, Some(&mut sel));
        }
        let first_narrow = seam_resized(&mut p, &mut v, 4, 4);
        let first_widen = seam_resized(&mut p, &mut v, 8, 4);
        let mut output = Vec::new();
        p.feed(&mut v, b"\r\nyyyyyyyy\r\n$", &mut output);
        let mut narrow = seam_resized(&mut p, &mut v, 4, 4);
        let widen = seam_resized(&mut p, &mut v, 8, 4);
        seam_send_each(&mut t, first_narrow, &mut flat, &mut seq, &mut sel);
        seam_send_each(&mut t, first_widen, &mut flat, &mut seq, &mut sel);
        assert_eq!(t.scrollback.rewraps() % 2, 0, "premise: the reply to the first widen settled, early");
        seam_send_each(&mut t, output, &mut flat, &mut seq, &mut sel);
        // The narrow's rows arrive; its ack and repaint are still unread.
        let ack = narrow
            .iter()
            .position(|r| matches!(r, Record::Control(Control::WinsizeAck)))
            .expect("premise: the producer acks the narrow");
        let reply = narrow.split_off(ack);
        assert!(!narrow.is_empty(), "premise: the narrow shed rows ahead of its ack");
        let held = flat.get(&t.scrollback, sel.cursor).unwrap();
        assert_eq!(held.block, crate::select::GRID_BLOCK, "premise: the cursor is on the grid");
        seam_send_each(&mut t, narrow, &mut flat, &mut seq, &mut sel);
        assert_eq!(t.scrollback.rewraps() % 2, 1, "rows of four columns open the re-cut");
        assert_eq!(t.scrollback.rows_here(), 0, "and hide nothing of a grid of eight");
        assert_eq!(end_text(&t, &flat, sel.cursor), "$", "the cursor is on the prompt");
        seam_send_each(&mut t, reply, &mut flat, &mut seq, &mut sel);
        assert_eq!(t.scrollback.rewraps() % 2, 1, "the repaint at four columns leaves it open");
        seam_send_each(&mut t, widen, &mut flat, &mut seq, &mut sel);
        assert_eq!(t.scrollback.rewraps() % 2, 0, "premise: the last reply settled the re-cut");
        assert_eq!(t.grid.cursor().0, 2, "premise: the last reply's prompt is row 2");
        assert_eq!(
            flat.get(&t.scrollback, sel.cursor).unwrap(),
            grid_row(2),
            "the cursor is on the prompt, not in history on the c line"
        );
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
        let rows = crate::select::Rows::of(&t.scrollback, 6);
        let mark = |t: &Tile, i: usize| {
            let fr = rows.get(&t.scrollback, i).unwrap();
            Mark { block: block_key(&t.scrollback, fr).unwrap(), item: fr.item, row: fr.row, obj: None }
        };
        let last = rows.len() - 1;
        let mut selection = crate::select::Sel::at(rows.hist(), crate::select::Stamp::default());
        selection.anchor = Some(40);
        let bands = selection_bands(&t.scrollback, &rows, &selection);
        let mut most = 0;
        for (at, bands) in [
            (None, None),
            (Some(0), None),
            (Some(50), bands),
            (Some(rows.hist() - 100), bands),
            (Some(rows.hist() - 3), None),
            (Some(rows.hist()), bands),
            (Some(last), None),
        ] {
            let mark = at.map(|i| mark(&t, i));
            let mut draw = |t: &mut Tile, h: usize, su: &mut i32| {
                let mut cart = Cartoon::new();
                let content = t.render_selected(&mut Canvas::list(&mut cart), w, h, &mut gs, &sheet, su, mark, bands.as_ref());
                let mut px = vec![0u32; w * h];
                cartoon::execute(&cart, &gs.packer.store, &cart.blobs, &mut px, w, None);
                let (mut held, mut flowed) = (Cartoon::new(), vec![1u32; w * h]);
                t.render_selected(&mut Canvas::onto(&mut held, &mut flowed, w), w, h, &mut gs, &sheet, su, mark, bands.as_ref());
                assert!(flowed == px, "a frame painted as it comes is the frame of its list");
                assert!(held.ops.is_empty() && held.blobs.blobs.is_empty(), "and leaves nothing behind");
                let copied: usize = cart.blobs.blobs.iter().map(|b| b.argb.capacity()).sum();
                (content, px, copied, cart.ops.len())
            };
            let (content, _, _, _) = draw(&mut t, 1, &mut 0);
            let (again, whole, _, ops) = draw(&mut t, content as usize, &mut 0);
            assert_eq!(again, content);
            let of_the_middle = whole.iter().filter(|&&p| p == 0xFF00_0000 | (64 * 450 + 32)).count();
            assert_eq!(of_the_middle, 4, "the tall picture is in each part and in the live tail");
            let max_up = content - h as i32;
            assert!(max_up > 4000, "premise: {content} px of content");
            for su in (0..max_up).step_by(331).chain([1, max_up - 1, max_up]) {
                let mut su = su;
                let (c, px, copied, n) = draw(&mut t, h, &mut su);
                assert_eq!(c, content);
                let top = (content - h as i32 - su) as usize;
                let differ = (0..h).find(|&y| px[y * w..][..w] != whole[(top + y) * w..][..w]);
                assert_eq!(differ, None, "row {differ:?} of the view at {su}, the cursor on {at:?}");
                most = most.max(copied);
                assert!(copied <= w * h, "{copied} pixels copied for a view of {}", w * h);
                assert!(n < ops / 2 || ops < 100, "{n} ops for a view, {ops} for all of it");
                assert!(t.live_laid.as_ref().is_some_and(|l| l.0.blobs.is_empty()), "no picture is held between frames");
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
                        t.render_selected(&mut Canvas::onto(&mut cart, &mut px, w), w, h, &mut gs, &sheet, &mut su, None, None);
                    });
                    let may = (64 * cols * rows + (128 << 10)) as isize;
                    assert!(!counts || most <= may, "{cols}x{rows}, {up} px up: {most} bytes, not {may}");
                    // Rows land between two frames, and the view keeps its line.
                    let row = |r: usize| (0..cols).map(|c| at(r, c)).collect();
                    t.apply(scrolled(&t, vec![false; 3], (0..3).map(row).collect()));
                    let ((), most, _) = crate::short::peak(|| {
                        t.render_selected(&mut Canvas::onto(&mut cart, &mut px, w), w, h, &mut gs, &sheet, &mut su, None, None);
                    });
                    assert!(!counts || most <= may, "{cols}x{rows}, {up} px up, rows landed: {most} bytes, not {may}");
                }
            }
            coloured().render_selected(&mut Canvas::onto(&mut cart, &mut px, w), w, h, &mut gs, &sheet, &mut { i32::MAX / 2 }, None, None);
            let mut whole = Cartoon::new();
            let mut again = vec![1u32; w * h];
            coloured().render(&mut whole, w, h, &mut gs, &sheet, &mut { i32::MAX / 2 }, None);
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
        let prov: Vec<_> = (0..3).map(|r| (line.src_item, line.src_row, from + 100 * r)).collect();
        for r in 0..3 {
            assert_eq!(live_row_spans(&laid, &prov, r, 100), [(line.y, line.h)], "row {r}");
        }
        assert!(line.segs.last().unwrap().len < 100, "premise: the second row does not show");
        assert_eq!(live_run_underline(&laid, &prov, 2, 5, 9, 1), [(line.y + line.h - 1, 300, 300)]);
        let (x, y, _) = crate::layout::caret_in_block(&laid, line.src_item, line.src_row, from + 250, &sheet);
        assert_eq!((x, y), (300, line.y), "a caret there is at the edge");
        let behind = |cols: usize| (line.src_item, line.src_row, from + cols);
        assert_eq!(live_row_spans(&laid, &[behind(0), behind(400)], 1, 100), []);
        assert_eq!(live_row_spans(&laid, &[behind(400)], 0, 100), [(line.y, line.h)], "what is before the screen's first row is its own");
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
                t.render_selected(&mut Canvas::onto(&mut cart, &mut px, w), w, h, &mut gs, &sheet, &mut 0, None, None);
            };
            if spare { draw() } else { crate::short::without_spare(draw) }
            let pages = gs.packer.store.pages.len();
            assert!(if spare { pages > 1 && gs.gen() == 1 } else { pages == 1 && gs.gen() > 2 }, "{pages} pages, store {}", gs.gen());
            frames.push(px);
        }
        assert!(frames[0] == frames[1], "the frame lacks something");
    }

    #[test]
    fn the_bands_are_the_selected_rows_and_no_other() {
        let mut t = daylight_tile(40, 4);
        for part in 0..3 {
            t.apply(osc(2 * part + 1, "zone;k=output"));
            for i in 0..5 {
                let cells = alloc::format!("part {part} line {i}").chars().map(cell).collect();
                t.apply(scrolled(&t, vec![false], vec![cells]));
            }
            if part < 2 {
                t.apply(osc(2 * part + 2, "/zone"));
            }
        }
        let rows = crate::select::Rows::of(&t.scrollback, 4);
        let (frozen, n) = (t.scrollback.frozen_blocks().len(), rows.len());
        assert!(frozen >= 2 && rows.hist() == 15 && n == 19, "premise: {frozen} frozen blocks, an open one and a grid");
        for (anchor, cursor) in (0..n).flat_map(|a| (0..n).map(move |c| (a, c))) {
            let mut sel = crate::select::Sel::at(cursor, crate::select::Stamp::default());
            sel.anchor = Some(anchor);
            let bands = selection_bands(&t.scrollback, &rows, &sel).unwrap();
            for i in 0..n {
                let fr = rows.get(&t.scrollback, i).unwrap();
                let has = bands.has(block_key(&t.scrollback, fr).unwrap(), fr.item, fr.row);
                assert_eq!(has, (anchor.min(cursor)..=anchor.max(cursor)).contains(&i), "row {i} of {anchor} to {cursor}");
            }
        }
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
}

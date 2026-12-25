#[cfg(test)]
use crate::layout::layout_block;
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
// and guaranteed by the producer (a pending CellDiff is flushed before every
// ScrollOff/Control/Mode), so a zone frame lands at the exact point between the
// cells it separates. This module runs NO VT parser and cuts NO zones itself:
// the kaua-term pre-digested the VT, and the Beacon cut rides the SAME
// `Transcript::feed` the console path uses (14.11.4), so the format-fuzz surface
// (parsing an untrusted per-tile stream) is one parser, audited once.

use alloc::collections::{BTreeSet, VecDeque};
use alloc::string::String;
use alloc::vec::Vec;

use crate::grid::Grid;
use crate::input::{inspects, Act, HeldKey};
use crate::inspect::{follow, Inspection, Note, Part, OPEN_KEY, TAIL_KEY};
use crate::layout::{
    block_gap_between, caret_in_block, layout_block_media, render_block, LaidBlock, LaidLine,
    Sheet,
};
use crate::menu::{obj_under, Placed};
use crate::mouse::{Frame, Mouse, Release, Shown};
use crate::raster::{GlyphSource, FACE_BODY, FACE_MONO};
use crate::transcript::{
    Block, BlockKind, SpanMap, SpanTag, Transcript, DEFAULT_MAX_BLOCKS, DEFAULT_MAX_COST,
    DEFAULT_MAX_LINES_PER_BLOCK,
};
use cartoon::{Cartoon, Op};
use kaua_term::{Control, Record, ScreenMode};
use libhalcyon::interaction_wire::MAX_TEXT;
use vt::{Palette, ATTR_ITALIC, ATTR_REVERSE, ATTR_UNDERLINE};

/// PL-4b-ii: a render's cached proportional live tail -- the laid live block,
/// the per-grid-row provenance `(item, row within the item, start column)`
/// (the row is `usize::MAX` for a plain line; a rebuilt table's rows and a
/// pre's lines share one item and differ by row), and the tail's screen-y --
/// that a click inverts through (`Tile::live_laid`).
type LiveLaid = (LaidBlock, Vec<(usize, usize, usize)>, i32);

/// What a key that copies or pastes leaves to the session.
#[derive(PartialEq, Eq, Debug)]
pub enum Clip {
    /// This text to its clipboard.
    Copy(Vec<u8>),
    /// Back to the prompt, with ut's paste key.
    Paste,
}

pub struct Tile {
    pub grid: Grid,
    pub media: crate::inlinecache::InlineCache,
    pub scrollback: Transcript,
    /// The frozen view a reader moves through in NOR and VIS (`inspect`);
    /// None while the keys are the program's.
    pub insp: Option<Inspection>,
    /// What `n` looks for, from one inspection to the next.
    query: String,
    mouse: Mouse,
    held: HeldKey,
    /// The size of the surface its last frame was painted for, or is to be.
    size: (i32, i32),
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
    /// The screen mode flipped and the producer's repaint of the screen it
    /// flipped to has not landed: the grid still shows the other one.
    screen_pending: bool,
    /// The frozen blocks' laid heights at `heights_width`, aligned to the
    /// scrollback's frozen deque (front-evicted, back-appended; block ids are
    /// strictly increasing along it). A frozen block's layout is width- and
    /// content-deterministic, so a few bytes per block are enough to position
    /// every block without laying it out -- a render then lays out ONLY the
    /// blocks that intersect the view. The old whole-history layout was a
    /// transient of ~1.8x the retained bytes, outside every budget: one tile
    /// with ~20K rows of history ended the whole session at its next paint.
    /// The entry carries the block's `exit` too: it is the ONE field a frozen
    /// block can still acquire (an exit mark floating in right after its
    /// zone closed lands on the last frozen block), and a non-zero code adds
    /// the badge line -- a height cached before it would misplace every block
    /// below. Any new post-freeze mutation must join this key.
    heights: VecDeque<(u64, Option<i64>, i32)>,
    heights_width: i32,
    /// The width the last render laid text at, for a key or a click that comes
    /// before the next; before the first, one that wraps nothing.
    lay_w: i32,
    /// H-4d: the last render's block placement -- (block id, or u64::MAX for
    /// the open block; screen y; height) for EVERY block, in transcript
    /// order -- the hit map for a click on an obj run and the anchor for the
    /// keyboard menu (the console's `frame`).
    pub frame: Frame,
    /// H-4d: serial -> span state, noted after every Beacon frame fed; the
    /// grid's cells and the scrolled-off rows resolve their spans through it.
    pub spans: SpanMap,
    /// Blocks laid out by the last `render` (the window's witness).
    pub laid_last: usize,
    /// Visual lines laid out by the last `render` (the transient's witness:
    /// bounded by the view plus the two whole blocks, never the history).
    pub laid_lines_last: usize,
    /// PL-4b-ii: the last proportional render's live tail -- (the laid live
    /// block, the per-grid-row provenance, the tail's screen-y) -- so a click
    /// on the tail (`grid_hit` / `grid_run_rect`) inverts through the SAME
    /// geometry the render painted, not the mono cell grid. None while the
    /// grid holds an app's frame (the tail is the mono `paint_grid`, hit by
    /// cell: the alt screen, and its last frame until the normal screen's
    /// repaint lands) and before the first render. Rebuilt every render
    /// (O(grid), never the history), so
    /// a stale cache never outlives one frame; a click uses the last frame's
    /// layout exactly as the block `frame` does.
    live_laid: Option<LiveLaid>,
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
    /// until that arrives and is the console path's only re-theme. A repaint
    /// is the caller's (`dirty`).
    pub fn set_palette(&mut self, old: Palette, new: Palette) {
        self.grid.remap_palette(old, new);
        self.scrollback.remap_palette(old, new);
        if let Some(i) = self.insp.as_mut() {
            i.remap_palette(old, new);
        }
        self.mouse.let_go();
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
            media: crate::inlinecache::InlineCache::new(max_cost / 2),
            insp: None,
            query: String::new(),
            mouse: Mouse::default(),
            held: HeldKey::default(),
            size: (0, 0),
            mode: ScreenMode::Normal,
            title: String::new(),
            fate: crate::chrome::Fate::Live,
            caret_on: true,
            exit: None,
            bell: false,
            pinned: false,
            screen_pending: false,
            heights: VecDeque::new(),
            heights_width: 0,
            lay_w: NEVER_LAID,
            frame: Vec::new(),
            spans: SpanMap::new(),
            laid_last: 0,
            laid_lines_last: 0,
            live_laid: None,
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

    /// H-4d: the span a grid cell was written under (None: no obj).
    fn grid_tag(&self, r: usize, c: usize) -> Option<SpanTag> {
        let cell = *self.grid.row(r).get(c)?;
        let t = self.spans.get(cell.span)?;
        if t.obj == 0 {
            None
        } else {
            Some(t)
        }
    }

    /// A grid run by key, its start column + 1: (start col, cols, its span).
    pub fn grid_run(&self, r: usize, key: u16) -> Option<(usize, usize, SpanTag)> {
        let start = (key as usize).checked_sub(1)?;
        let t = self.grid_tag(r, start)?;
        let row = self.grid.row(r);
        let mut c = start;
        while c < row.len() && self.grid_tag(r, c) == Some(t) {
            c += 1;
        }
        Some((start, c - start, t))
    }

    /// The (type, resolved ref) a grid run presents.
    pub fn grid_run_obj(&self, r: usize, key: u16) -> Option<(&str, &str)> {
        let (_, _, t) = self.grid_run(r, key)?;
        self.scrollback.obj_in_block(t.block, t.obj)
    }

    /// The run key (start col + 1) for the obj at grid cell (r, col), walking
    /// left to the run's start; None if the cell carries no obj.
    fn run_key_at(&self, r: usize, col: usize) -> Option<u16> {
        let t = self.grid_tag(r, col)?;
        let mut start = col;
        while start > 0 && self.grid_tag(r, start - 1) == Some(t) {
            start -= 1;
        }
        Some((start as u16).saturating_add(1))
    }

    /// The obj run under a tail-relative point: (grid row, run key). While the
    /// grid holds a normal-screen frame the tail is proportional (PL-4b), so
    /// the click inverts through the last render's cached layout -- `x`/`y`
    /// relative to the tail's top-left (the caller subtracts the tail's
    /// screen-y): the laid line under `y`, its logical column under `x`, then
    /// the `prov` inverse back to the grid (row, col). While it holds an app's
    /// frame there is no cache, so it falls back to the mono cell grid (`cw` x
    /// `ch`), the geometry `paint_grid` uses.
    pub fn grid_hit(&self, x: i32, y: i32, cw: i32, ch: i32) -> Option<(usize, u16)> {
        if x < 0 || y < 0 {
            return None;
        }
        match &self.live_laid {
            Some((live_lb, prov, _)) => {
                let line = live_lb.lines.iter().find(|l| y >= l.y && y < l.y + l.h)?;
                let col = col_at_x(line, x)?;
                let cols = self.grid.dims().0;
                let (r, rc) = prov_inverse(prov, line.src_item, line.src_row, col, cols)?;
                self.run_key_at(r, rc).map(|k| (r, k))
            }
            None => {
                if cw <= 0 || ch <= 0 {
                    return None;
                }
                let (r, c) = ((y / ch) as usize, (x / cw) as usize);
                self.run_key_at(r, c).map(|k| (r, k))
            }
        }
    }

    /// The tail-relative display rect (x, y, w, h) of grid run (r, key): the
    /// proportional x-extent + laid-line y/h from the cached layout, or the
    /// mono cell rect (`cw` x `ch`) while the grid holds an app's frame /
    /// before a render. A soft-wrapped run reports its FIRST laid piece (this rect only
    /// rides the menu-witness say line; the menu anchors at the pointer). None
    /// when the cell carries no run.
    pub fn grid_run_rect(&self, r: usize, key: u16, cw: i32, ch: i32) -> Option<(i32, i32, i32, i32)> {
        let (c0, n, _) = self.grid_run(r, key)?;
        match &self.live_laid {
            Some((live_lb, prov, _)) => {
                let &(item, row, start) = prov.get(r)?;
                let (a, b) = (start + c0, start + c0 + n);
                for line in live_lb.lines.iter() {
                    if line.src_item != item || line.src_row != row {
                        continue;
                    }
                    let lo = line.segs.first().map(|s| s.src_col).unwrap_or(0);
                    let hi = line
                        .segs
                        .last()
                        .map(|s| s.src_col + s.refs.len())
                        .unwrap_or(lo);
                    let (aa, bb) = (a.max(lo), b.min(hi));
                    if aa >= bb {
                        continue;
                    }
                    let x0 = line_col_x(line, aa);
                    let x1 = line_col_x(line, bb);
                    return Some((x0, line.y, (x1 - x0).max(1), line.h));
                }
                None
            }
            None => Some((c0 as i32 * cw, r as i32 * ch, (n as i32 * cw).max(1), ch)),
        }
    }

    /// The block the last render showed under a frame key. None for the live
    /// grid, which is cells.
    fn shown(&self, key: u64) -> Option<&Block> {
        match (key, self.insp.as_ref()) {
            (GRID_KEY, i) => i?.block(&self.scrollback, Part::Tail),
            (OPEN_KEY, Some(i)) => i.block(&self.scrollback, Part::Open),
            (OPEN_KEY, None) => Some(self.scrollback.open_block()),
            _ => self.scrollback.frozen_blocks().iter().find(|b| b.id == key),
        }
    }

    /// A block as the last render laid it.
    fn lay(&self, b: &Block, sheet: &Sheet, gs: &mut GlyphSource) -> LaidBlock {
        layout_block_media(b, self.lay_w, sheet, gs, Some(&self.media))
    }

    /// The object at a point of the surface, as the last render laid it.
    pub fn obj_at(&self, x: i32, y: i32, sheet: &Sheet, gs: &mut GlyphSource) -> Option<Placed> {
        let (key, by) = self.hit(y)?;
        let ((rx, ry, rw, rh), ty, refv) = match self.shown(key) {
            Some(b) => obj_under(b, &self.lay(b, sheet, gs), x, y - by)?,
            None => {
                let (cw, ch, _) = gs.mono_cell();
                let (r, k) = self.grid_hit(x, y - by, cw, ch)?;
                let (ty, refv) = self.grid_run_obj(r, k)?;
                (self.grid_run_rect(r, k, cw, ch)?, ty.into(), refv.into())
            }
        };
        Some(((rx, by + ry, rw, rh), ty, refv))
    }

    /// The object at the inspection's caret, or the first on its row, as the
    /// last render laid it.
    pub fn obj_at_caret(&self, sheet: &Sheet, gs: &mut GlyphSource) -> Option<Placed> {
        let i = self.insp.as_ref()?;
        let (part, ((rx, ry, rw, rh), ty, refv)) =
            i.object_box(&self.scrollback, sheet, gs, |b, gs| self.lay(b, sheet, gs))?;
        let key = i.key_of(&self.scrollback, part)?;
        let by = self.frame.iter().find(|f| f.0 == key)?.1;
        Some(((rx, by + ry, rw, rh), ty, refv))
    }

    /// The view as it is, with a caret in it where the program's is
    /// (docs/HALCYON-INTERACTION-TRANSCRIPT.md).
    fn freeze(&self) -> Inspection {
        let app = !self.holds_normal_frame();
        let (tail, prov) = if app { self.app_tail() } else { self.live_tail() };
        let (row, col, _) = self.grid.cursor();
        let at = match prov.get(row) {
            Some(&(item, usize::MAX, start)) => (item, 0, start + col),
            Some(&(item, sub, start)) => (item, sub, start + col),
            None => (usize::MAX, 0, 0),
        };
        let mut i = Inspection::new(&self.scrollback, tail, at);
        i.query = self.query.clone();
        i.pinned = self.pinned;
        i.ended = matches!(self.fate, crate::chrome::Fate::Ended(_));
        i.app = app;
        i
    }

    /// Move through a frozen view from here on. Output goes on into the
    /// transcript, whose budget the copies are charged to.
    pub fn inspect(&mut self) {
        let i = self.freeze();
        self.scrollback.set_held(i.cost());
        self.insp = Some(i);
        self.mouse.let_go();
    }

    /// Back to the live screen.
    pub fn leave_inspection(&mut self) {
        if let Some(i) = self.insp.take() {
            self.query = i.query;
        }
        self.scrollback.set_held(0);
        self.mouse.let_go();
    }

    /// The mouse, over what the last frame showed, for as long as `f` takes;
    /// `h` is the surface's height. A drag may have begun an inspection.
    fn with_mouse<R>(
        &mut self,
        h: i32,
        sheet: &Sheet,
        gs: &mut GlyphSource,
        f: impl FnOnce(&Tile, &mut Mouse, &mut Option<Inspection>, &mut Shown<'_>, &mut GlyphSource) -> R,
    ) -> R {
        let mut mouse = core::mem::take(&mut self.mouse);
        let mut insp = self.insp.take();
        let mut frame = core::mem::take(&mut self.frame);
        let was = insp.is_some();
        let mut lay = |b: &Block, gs: &mut GlyphSource| self.lay(b, sheet, gs);
        let mut s = Shown { t: &self.scrollback, frame: &mut frame, h, sheet, lay: &mut lay };
        let r = f(self, &mut mouse, &mut insp, &mut s, gs);
        if let Some(i) = insp.as_ref().filter(|_| !was) {
            self.scrollback.set_held(i.cost());
        }
        (self.mouse, self.insp, self.frame) = (mouse, insp, frame);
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
    }

    /// The surface has this size now.
    pub fn surface(&mut self, size: (i32, i32)) {
        if core::mem::replace(&mut self.size, size) != size {
            self.let_go();
        }
    }

    /// The left button went down there at `now`.
    pub fn press(&mut self, now: u64, h: i32, sheet: &Sheet, gs: &mut GlyphSource) {
        let object = self.mouse.at().and_then(|(x, y)| self.obj_at(x, y, sheet, gs));
        self.with_mouse(h, sheet, gs, |t, m, insp, s, gs| {
            m.press(now, object, insp, || t.freeze(), s, gs)
        })
    }

    /// Take a drag to where the pointer is, or on past the view's edge.
    /// Whether that shows.
    pub fn drag(&mut self, now: u64, h: i32, sheet: &Sheet, gs: &mut GlyphSource) -> bool {
        self.with_mouse(h, sheet, gs, |_, m, insp, s, gs| m.drag(now, insp, s, gs))
    }

    /// When a drag held at the view's edge goes on.
    pub fn drag_due(&self) -> Option<u64> {
        self.mouse.due()
    }

    /// The left button came up.
    pub fn release(&mut self, now: u64, h: i32, sheet: &Sheet, gs: &mut GlyphSource) -> Release {
        self.with_mouse(h, sheet, gs, |_, m, insp, s, gs| m.release(now, insp, s, gs))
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
        let Some(mut i) = self.insp.take() else {
            return Act::Nothing;
        };
        let act = i.key(&self.scrollback, key, half, sheet, gs, |b, gs| self.lay(b, sheet, gs));
        self.insp = Some(i);
        act
    }

    /// The keys that copy and paste, with Space before them or without: what
    /// the session is to do for one, or the bar says why there is nothing.
    /// `clipboard`: the session has one.
    /// `alive`: its program runs.
    pub fn clip(&mut self, act: Act, clipboard: bool, alive: bool) -> Option<Clip> {
        let at_prompt = alive && self.at_prompt();
        let i = self.insp.as_mut()?;
        let why = match act {
            _ if !clipboard => Note::NoClipboard,
            Act::Yank => Note::SpaceY,
            Act::Paste => Note::SpaceP,
            Act::ClipCopy => match i.copy(&self.scrollback, MAX_TEXT) {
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
        self.normal_screen_shown() && !self.scrollback.running()
    }

    /// Go on with the inspection's search for a slice; whether it ended.
    pub fn search(&mut self) -> bool {
        self.insp.as_mut().is_some_and(|i| i.search(&self.scrollback))
    }

    /// The live grid as the block a normal screen shows it as, and where each
    /// grid row is in it (`Transcript::live_block`). Only the rows with
    /// content: a screen of trailing blanks below the prompt is not painted
    /// (the bottom-anchored view would else float the prompt mid-tile).
    fn live_tail(&self) -> (Block, Vec<(usize, usize, usize)>) {
        self.scrollback.live_block(
            self.grid.cells(),
            self.grid.dims().0,
            self.grid.content_rows(),
            self.grid.wrapped(),
            &self.spans,
            self.grid.top_continues(),
        )
    }

    /// The same of a full-screen program's screen: a line for each of its
    /// rows, whatever it meant by them.
    fn app_tail(&self) -> (Block, Vec<(usize, usize, usize)>) {
        let (cols, rows) = (self.grid.dims().0, self.grid.content_rows());
        self.scrollback
            .live_block(self.grid.cells(), cols, rows, &alloc::vec![false; rows], &SpanMap::new(), false)
    }

    /// Text and raster retention split one per-pane allowance; a quota change
    /// invalidates all height entries whose inline references may have expired.
    pub fn set_content_budget(&mut self, bytes: usize) {
        self.scrollback.set_max_cost(bytes / 2);
        if self.media.set_limit(bytes / 2) { self.heights.clear(); }
    }

    /// TC-1b (HALCYON 14.13): the user's Super+K -- forget this tile's
    /// history and nothing else. What the span ring names survives as husks
    /// -- a superset of what the live cells resolve, as it must be: a diff in
    /// flight and a hidden main screen carry older serials -- and an inline
    /// image stays while an object that survived names it. The pin goes with
    /// the history it pinned against, the last frame's placements with the
    /// blocks they placed, and an inspection with what it showed.
    pub fn forget_history(&mut self) {
        self.leave_inspection();
        let named = self.spans.named();
        // An image no object names yet is still to be captioned (`view`
        // uploads first): it is not history, so it stays.
        let captioned: BTreeSet<u128> = self
            .scrollback
            .objs()
            .filter_map(|(ty, refv)| crate::inlinecache::image_id(ty, refv))
            .collect();
        self.scrollback.forget(&named);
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
                changed,
                cursor,
                wrapped,
                top_continues,
            } => {
                // A cell written after the open `rule` frame (its serial at
                // or past the rule's) is the line the rule precedes: the
                // episode ends here, not at an op (transcript::end_rule). A
                // scroll re-reports older cells with their OLD serials, so
                // it does not end it; a bare newline changes no cell.
                if let Some(rule) = self.scrollback.rule_open() {
                    if changed.iter().any(|(_, _, c)| c.span >= rule && c.span != 0) {
                        self.scrollback.end_rule();
                    }
                }
                self.grid.apply_celldiff(&changed, cursor, &wrapped, top_continues);
                self.screen_pending = false;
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
            }
            Record::ScrollOff { rows, wrapped } => {
                // Output has filled the screen: the view flows again.
                self.pinned = false;
                self.scrollback
                    .push_scrolled_rows(&rows, &wrapped, &self.spans)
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
            // The down-channel resize was applied on the pts; the repaint of
            // the whole grid that follows says all a tile needs of it.
            Control::WinsizeAck => {}
            // The erased rows arrived first, as history. An erase claimed on
            // the alt screen is not the normal screen's, whatever the
            // producer says.
            Control::ScreenErased => {
                if self.mode == ScreenMode::Normal {
                    self.pinned = true;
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
        // screen's repaint is still on its way.
        self.grid.resize(cols, rows, self.normal_screen_shown());
        self.mouse.let_go();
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
        self.held.takes(code, value, begins, self.insp.is_some())
    }

    /// Whether a key begins an inspection: Esc's press on the normal screen,
    /// `inspects`' on any.
    pub fn begins(&self, code: u16, rune: u32, mods: u16, value: u32) -> bool {
        self.insp.is_none()
            && value == 1
            && (inspects(code, mods) || (self.normal_screen_shown() && rune == 0x1b))
    }

    /// Whether the paint due at `now` waits for the program to close its
    /// frame. What a reader sees shows none of it, and never waits.
    pub fn holds(&mut self, now: u64) -> bool {
        self.insp.is_none() && self.hold.holds(now)
    }

    /// Whether a paint is waiting so.
    pub fn waits(&self) -> bool {
        self.insp.is_none() && self.hold.waiting()
    }

    /// `Some(code)` once the hosted child has exited (the teardown trigger,
    /// 14.11.10).
    pub fn exited(&self) -> Option<i32> {
        self.exit
    }

    /// Take + clear the pending bell affordance (the render rings it once).
    pub fn take_bell(&mut self) -> bool {
        core::mem::replace(&mut self.bell, false)
    }

    /// Does this tile paint a caret at all, before section 10's blink is
    /// applied? The grid's own cursor visibility (the child's DECTCEM, which
    /// 14.7 keeps as the policy across a focus loss) AND 14.6's rule that a
    /// retained tile has no caret under the Instrument profile. An inspected
    /// tile shows the reader's caret, which does not blink, and not this one.
    ///
    /// Public because the blink's DIRTY rule needs exactly this question: a
    /// step that no tile can show must not repaint anything. `render` asks it
    /// too, so the two cannot answer differently -- the alternative was a
    /// second copy of the conjunction in the session loop, which is the shape
    /// that has to be re-pointed by hand every time the painter's rule moves.
    pub fn paints_caret(&self, inst: bool) -> bool {
        self.insp.is_none()
            && self.grid.cursor().2
            && !(inst && self.fate != crate::chrome::Fate::Live)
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
    /// Layout is windowed: the frozen blocks' heights come from the cache
    /// (filled once per block per width), the exact content height and every
    /// block's screen-y follow from them, and only the blocks intersecting
    /// the view are laid out, each dropped after it renders. The open block
    /// (the one block no cache can position: it changes) is laid out whole
    /// every render and stays alive across the walk, so at most TWO laid
    /// blocks exist at once, and a block that merely touches the view is
    /// laid out whole -- the transient is O(view + 2 x the open-block cap),
    /// `OPEN_BLOCK_MAX_COST` bounding both, whatever the history holds and
    /// wherever the view scrolled.
    ///
    /// `scroll_up` is the view's offset from the bottom, in pixels, and is
    /// written back clamped. While the transcript is inspected, the frozen
    /// view is shown in place of all of the above, over an app's frame too,
    /// and its caret drags `scroll_up` (Helix: the view follows the cursor).
    pub fn render(
        &mut self,
        cart: &mut Cartoon,
        w: usize,
        h: usize,
        gs: &mut GlyphSource,
        sheet: &Sheet,
        scroll_up: &mut i32,
    ) -> i32 {
        // Out of the tile for as long as it takes, for the borrows' sake.
        let mut insp = self.insp.take();
        if let Some(i) = insp.as_mut() {
            i.show(&self.scrollback, scroll_up);
        }
        let content_h = self.render_view(cart, w, h, gs, sheet, scroll_up, insp.as_ref());
        if let Some(i) = insp.as_mut() {
            i.shown(*scroll_up);
        }
        self.insp = insp;
        content_h
    }

    #[allow(clippy::too_many_arguments)]
    fn render_view(
        &mut self,
        cart: &mut Cartoon,
        w: usize,
        h: usize,
        gs: &mut GlyphSource,
        sheet: &Sheet,
        scroll_up: &mut i32,
        insp: Option<&Inspection>,
    ) -> i32 {
        cart.reset();
        // HALCYON-INSTRUMENT 14.7 under the Instrument profile: the raw
        // application grid fills the content rect in `terminal_bg`, the
        // right/bottom remainder included (the grid rounds down to whole
        // cells); the rich document sits on `open` (the sheet's ground),
        // and the legacy pane keeps its surface in both modes.
        let inst = sheet.profile == libhalcyon::instrument::Profile::Instrument;
        let app = insp.is_none() && !self.holds_normal_frame();
        let ground = if inst && app {
            sheet.theme.terminal.bg
        } else {
            sheet.ground
        };
        cart.ops.push(Op::Clear { color: ground });
        let (_cw, cell_h, _base) = gs.mono_cell();
        let grid_h = self.grid.dims().1 as i32 * cell_h;
        self.laid_last = 0;
        self.laid_lines_last = 0;
        self.frame.clear();
        // HALCYON-INSTRUMENT 14.6, under the Instrument profile only (the
        // legacy affordance is byte-identical): a DISCONNECTED tile's body
        // is prepended a notice strip, so the view starts below it; an
        // ENDED tile's content grows by its final line.
        let top = if inst && self.fate == crate::chrome::Fate::Disconnected {
            notice_strip_h(sheet, gs)
        } else {
            0
        };
        // (Not in a view frozen before the program ended.)
        let ended_line = match self.fate {
            crate::chrome::Fate::Ended(code) if inst && insp.is_none_or(|i| i.ended) => {
                Some((code, ended_line_h(sheet, gs)))
            }
            _ => None,
        };

        if app {
            // The tail is the mono grid -- the app's last frame too, until the
            // normal screen's repaint lands; a click hits it by cell, not
            // through a proportional cache -- drop any stale normal-mode
            // layout so `grid_hit` takes the mono path.
            self.live_laid = None;
            paint_grid(cart, &self.grid, 0, top, gs, sheet, ground);
            if top > 0 {
                paint_notice_strip(cart, w, top, sheet, gs);
            }
            return grid_h + top;
        }

        let widthi = w as i32;
        let view_end = h as i32;
        let viewh = h as i32 - top;
        // The gap after a block depends on the pair (a prompt runs into
        // its output as one entry), so it is read per index by the walks
        // below. A frozen block that laid nothing (cells mode keeps a
        // zone-less block alive for its obj table even when its text is
        // still on the grid) takes no gap either -- else every such block
        // is a phantom band.
        let blocks = insp.map_or(self.scrollback.frozen_blocks().len(), |i| i.frozen_left(&self.scrollback));
        let frozen_kinds: Vec<BlockKind> = self
            .scrollback
            .frozen_blocks()
            .iter()
            .take(blocks)
            .map(|b| b.kind)
            .collect();
        let open_kind = insp
            .and_then(|i| i.block(&self.scrollback, Part::Open))
            .unwrap_or(self.scrollback.open_block())
            .kind;
        let gap_after = |i: usize, hgt: i32| -> i32 {
            if hgt == 0 {
                return 0;
            }
            let next = frozen_kinds.get(i + 1).copied().unwrap_or(open_kind);
            let this = frozen_kinds.get(i).copied().unwrap_or(open_kind);
            block_gap_between(this, next, sheet)
        };
        // 7.7: the indicator's lane is reserved INSIDE the viewport on
        // overflow, so the layout width follows the last frame's decision
        // and a flip re-lays once, here. Stable, because narrowing never
        // shortens wrapped content: what overflows at the full width
        // overflows at the narrower one, and what fits at the narrower fits
        // at the full. Nothing under legacy (the lane is 0).
        let lane = crate::indicator::lane(sheet);
        let mut passes = 0u8;
        let (lay_w, open_lb, live_lb, prov, total, tail_gap, content_h) = loop {
            passes += 1;
            let lay_w = widthi - if self.lane { lane } else { 0 };
            self.laid_last += self.sync_heights(lay_w, sheet, gs);
            // The exact content height from the cached heights: the top
            // padding, every frozen block plus its trailing gap, then the
            // open block (the newest, un-frozen history; no trailing gap --
            // the grid follows it directly as the live tail), the tail, and
            // the bottom padding.
            let mut total = sheet.pad_top;
            for (i, &(_, _, hgt)) in self.heights.iter().take(blocks).enumerate() {
                total += hgt + gap_after(i, hgt);
            }
            let open_b = insp
                .and_then(|i| i.block(&self.scrollback, Part::Open))
                .unwrap_or(self.scrollback.open_block());
            let open_lb = layout_block_media(open_b, lay_w, sheet, gs, Some(&self.media));
            self.laid_last += 1;
            self.laid_lines_last += open_lb.lines.len();
            total += open_lb.height;

            // PL-4: the live grid renders PROPORTIONALLY as the normal-mode
            // tail (HALCYON 14.13) -- its soft-wrapped rows joined into
            // logical lines and re-wrapped at the tile width, replacing the
            // fixed mono grid. `prov` maps a grid row -> (logical line, start
            // col); a frozen tail has no grid behind it.
            let live;
            let (live_b, prov) = match insp.and_then(|i| i.block(&self.scrollback, Part::Tail)) {
                Some(b) => (b, Vec::new()),
                None => {
                    let (b, prov) = self.live_tail();
                    live = b;
                    (&live, prov)
                }
            };
            let live_lb = layout_block_media(live_b, lay_w, sheet, gs, Some(&self.media));
            self.laid_last += 1;
            self.laid_lines_last += live_lb.lines.len();

            // HALCYON 14.13: after a clear the live tail starts where a fresh
            // tile's does -- under its own top padding, the history ending at
            // the view's top edge with a full view reserved below it --
            // whatever the typeface metrics. A tile with no history is laid
            // that way already.
            let pin = insp.map_or(self.pinned, |i| i.pinned) && total > sheet.pad_top;
            let tail_gap = if pin { sheet.pad_top } else { 0 };
            let natural = total
                + tail_gap
                + live_lb.height
                + ended_line.map_or(0, |(_, lh)| lh)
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
                break (lay_w, open_lb, live_lb, prov, total, tail_gap, content_h);
            }
            if overflow == self.lane {
                break (lay_w, open_lb, live_lb, prov, total, tail_gap, content_h);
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
                    break (lay_w, open_lb, live_lb, prov, total, tail_gap, content_h);
                }
                self.lane = true;
                continue;
            }
            self.lane = overflow;
        };
        self.lane_passes = passes;
        self.lay_w = lay_w;

        // The reader's caret drags the view: find its displayed line in the
        // content (a frozen block's top from the cached heights; the other two
        // parts are laid already) and bring that into view.
        let sb = &self.scrollback;
        if let Some((i, part)) = insp.and_then(|i| Some((i, i.caret_part(sb)?))) {
            let (top, line) = match part {
                Part::Frozen(n) => {
                    let above = self.heights.iter().take(n).enumerate();
                    let top = above.map(|(k, &(_, _, hgt))| hgt + gap_after(k, hgt)).sum::<i32>();
                    let laid = i.block(sb, part).map(|b| layout_block_media(b, lay_w, sheet, gs, Some(&self.media)));
                    (sheet.pad_top + top, laid.and_then(|l| i.caret_line(sb, &l, sheet)))
                }
                Part::Open => (total - open_lb.height, i.caret_line(sb, &open_lb, sheet)),
                Part::Tail => (total + tail_gap, i.caret_line(sb, &live_lb, sheet)),
            };
            if let Some((y, h)) = line {
                *scroll_up = follow(*scroll_up, content_h, viewh, (top + y, h));
            }
        }
        *scroll_up = (*scroll_up).clamp(0, (content_h - viewh).max(0));
        let su = *scroll_up;
        let y0 = top
            + if content_h <= viewh {
                0
            } else {
                viewh - content_h + su
            };

        // Bottom-anchor [scrollback][grid]: walk the blocks by their cached
        // heights, laying out + rendering only those that intersect the view.
        let mut y = y0 + sheet.pad_top;
        for (i, (b, &(_, _, hgt))) in self
            .scrollback
            .frozen_blocks()
            .iter()
            .zip(self.heights.iter())
            .take(blocks)
            .enumerate()
        {
            self.frame.push((b.id, y, hgt));
            if y + hgt >= 0 && y <= view_end {
                let lb = layout_block_media(b, lay_w, sheet, gs, Some(&self.media));
                debug_assert_eq!(lb.height, hgt, "a frozen block's height is deterministic");
                render_block(cart, &lb, y, gs);
                if let Some(ins) = insp {
                    ins.paint(&self.scrollback, Part::Frozen(i), cart, &lb, y, view_end, sheet, gs);
                }
                self.laid_last += 1;
                self.laid_lines_last += lb.lines.len();
            }
            y += hgt + gap_after(i, hgt);
        }
        self.frame.push((OPEN_KEY, y, open_lb.height));
        if y + open_lb.height >= 0 && y <= view_end {
            render_block(cart, &open_lb, y, gs);
            if let Some(i) = insp {
                i.paint(&self.scrollback, Part::Open, cart, &open_lb, y, view_end, sheet, gs);
            }
        }
        y += open_lb.height + tail_gap;
        // `y` is now the grid tail's screen-y (== y0 + total + tail_gap). H-4d: the
        // live grid is the virtual trailing block (14.11.5) -- in the frame
        // under GRID_KEY.
        self.frame.push((GRID_KEY, y, live_lb.height));
        render_block(cart, &live_lb, y, gs);
        if let Some(i) = insp {
            i.paint(&self.scrollback, Part::Tail, cart, &live_lb, y, view_end, sheet, gs);
        }
        // The caret: ONE source of truth (the grid cursor), placed at the
        // proportional x of its character boundary (HALCYON 14.13; subsumes s2,
        // the stray cursor adrift from the rows).
        let (cr, cc, _) = self.grid.cursor();
        // Section 10's blink is the SECOND conjunct, and it is separate from
        // `paints_caret` on purpose: that predicate answers "is there a caret
        // here at all", which is what decides whether a blink step has to
        // repaint this tile, while `caret_on` answers "is it up right now".
        // Folding the two would make the dirty rule mark every tile at every
        // step, caret or no caret.
        let caret = self.paints_caret(inst) && self.caret_on;
        if caret {
            if let Some(&(item, row, start)) = prov.get(cr) {
                let (cx, cy, chh) = caret_in_block(&live_lb, item, row, start + cc, sheet);
                cart.ops.push(Op::Rect {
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
                paint_ended_line(cart, code, ly, sheet, gs);
            }
        }
        if top > 0 {
            paint_notice_strip(cart, w, top, sheet, gs);
        }
        // 7.7: the position indicator, over everything, only while the
        // content overflows (the lane it sits in is already reserved).
        if self.lane {
            let scroll = (content_h - viewh) - su;
            if let Some((x, y, tw, th)) =
                crate::indicator::thumb_rect(widthi, top, viewh, content_h, scroll, sheet)
            {
                cart.ops.push(Op::Rect {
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
        // are done being borrowed); `grid_hit` / `grid_run_rect` invert through
        // it until the next render replaces it.
        self.live_laid = Some((live_lb, prov, y));
        content_h
    }

    /// Drop every cached height: a SHEET change (a display scale change,
    /// HALCYON-SCALE 6) re-sizes every block at the same width, which the
    /// width key alone cannot see.
    pub fn invalidate_heights(&mut self) {
        self.mouse.let_go();
        self.heights.clear();
        self.heights_width = 0;
    }

    /// Bring the height cache in line with the frozen deque at `width`:
    /// a width change invalidates everything; blocks evicted at the front
    /// drop off; blocks frozen since the last render are laid out ONCE for
    /// their height and dropped. Returns the number of blocks laid out.
    fn sync_heights(&mut self, width: i32, sheet: &Sheet, gs: &mut GlyphSource) -> usize {
        if self.heights_width != width {
            self.heights.clear();
            self.heights_width = width;
        }
        let frozen = self.scrollback.frozen_blocks();
        // Front eviction: ids are strictly increasing along the deque, so
        // every cached id below the oldest live block's is gone.
        if let Some(oldest) = frozen.front().map(|b| b.id) {
            while self.heights.front().is_some_and(|&(id, _, _)| id < oldest) {
                self.heights.pop_front();
            }
        } else {
            self.heights.clear();
        }
        // Pairwise alignment on (id, exit): any disagreement truncates the
        // cache there, and the tail is re-laid below -- a floating exit mark
        // landing on the last frozen block re-lays exactly that block.
        let mut keep = 0;
        for (cached, b) in self.heights.iter().zip(frozen.iter()) {
            if cached.0 != b.id || cached.1 != b.exit {
                break;
            }
            keep += 1;
        }
        self.heights.truncate(keep);
        let mut laid = 0;
        for b in frozen.iter().skip(self.heights.len()) {
            let lb = layout_block_media(b, width, sheet, gs, Some(&self.media));
            self.heights.push_back((b.id, b.exit, lb.height));
            laid += 1;
        }
        laid
    }
}

const NEVER_LAID: i32 = 1 << 20;

/// H-4d: the frame key of the live grid, the virtual trailing block, or of
/// an inspection's copy of it.
pub const GRID_KEY: u64 = TAIL_KEY;

/// Paint the live grid's cells at screen origin `(x0, y0)` into `cart` (a mono
/// cell store: per-cell bg rect when it differs from the ground, then the glyph,
/// then the underline; the block cursor beam last). Out-of-range is impossible
/// -- `Grid::row` and `Grid::cursor` are already clamped (grid.rs), the tile
/// trust boundary (14.11.12).
/// PL-4: the x of column `col` within ONE laid line (line-scoped, for the
/// per-line banding + underline geometry). Past the line's content -> its end.
fn line_col_x(line: &LaidLine, col: usize) -> i32 {
    for seg in line.segs.iter() {
        let n = seg.refs.len();
        if col >= seg.src_col && col < seg.src_col + n {
            return seg.xs[col - seg.src_col];
        }
    }
    line.segs.last().map(|s| s.x_end).unwrap_or(0)
}

/// PL-4b: the logical column of laid line `line` under block-relative x `x` --
/// the seg whose [x, x_end) contains it, then the glyph cell within it (each
/// glyph owns [xs[i], xs[i+1])). None past the content: a click beyond the last
/// glyph, or in a gap between runs, hits no cell (so no run).
fn col_at_x(line: &LaidLine, x: i32) -> Option<usize> {
    for seg in line.segs.iter() {
        if x >= seg.x && x < seg.x_end {
            let n = seg.refs.len();
            for i in 0..n {
                let hi = if i + 1 < n { seg.xs[i + 1] } else { seg.x_end };
                if x < hi {
                    return Some(seg.src_col + i);
                }
            }
            return Some(seg.src_col + n.saturating_sub(1));
        }
    }
    None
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
fn paint_ended_line(cart: &mut Cartoon, code: i32, y: i32, sheet: &Sheet, gs: &mut GlyphSource) {
    let px = sheet.px(STATE_PX);
    let (asc, _) = state_line(gs, sheet);
    let mut text = String::from("Process ended \u{b7} exit ");
    let _ = core::fmt::write(&mut text, format_args!("{}", code));
    let (refs, _) = gs.shape_run(FACE_BODY, px, text.chars());
    if !refs.is_empty() {
        cart.push_glyphs(gs.gen(), sheet.pad_x, y + sheet.block_gap + asc, sheet.inst.secondary, &refs);
    }
}

/// The disconnected tile's notice strip over the top `h` rows: `header`
/// ground, a 1 px `separator` below, the `error` `!` then the text in
/// `secondary`, at the strip's paddings, vertically centred.
fn paint_notice_strip(cart: &mut Cartoon, w: usize, h: i32, sheet: &Sheet, gs: &mut GlyphSource) {
    let i = &sheet.inst;
    cart.ops.push(Op::Rect {
        x: 0,
        y: 0,
        w: w as u32,
        h: h.max(0) as u32,
        color: i.header,
    });
    let hair = sheet.hairline.max(1);
    cart.ops.push(Op::Rect {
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
    let (bang, bw) = gs.shape_run(FACE_BODY, px, "!".chars());
    let gen = gs.gen();
    if !bang.is_empty() {
        cart.push_glyphs(gen, x, base, i.error, &bang);
    }
    let (refs, _) = gs.shape_run(FACE_BODY, px, NOTICE_TEXT.chars());
    if !refs.is_empty() {
        cart.push_glyphs(gen, x + bw + sheet.ipx(NOTICE_PAD_Y), base, i.secondary, &refs);
    }
}

fn paint_grid(
    cart: &mut Cartoon,
    grid: &Grid,
    x0: i32,
    y0: i32,
    gs: &mut GlyphSource,
    sheet: &Sheet,
    ground: u32,
) {
    let (cw, ch, base) = gs.mono_cell();
    let (cols, rows) = grid.dims();
    let gen = gs.gen(); // stable across this frame: glyph() inserts never regen
    for r in 0..rows {
        let cy = y0 + r as i32 * ch;
        for c in 0..cols {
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
                cart.ops.push(Op::Rect {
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
                if let Some(gref) = gs.glyph(face, sheet.mono_grid_px, cell.ch) {
                    cart.push_glyphs(gen, cx, cy + base, fg, &[gref]);
                }
            }
            if cell.attrs & ATTR_UNDERLINE != 0 {
                cart.ops.push(Op::Rect {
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
        cart.ops.push(Op::Rect {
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
    use crate::transcript::Item;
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

    #[test]
    fn a_celldiff_clearing_the_top_flag_finalizes_the_held_fragment() {
        // A soft-wrapped row scrolls off (held as a fragment); the producer's
        // CellDiffs say row 0 continues it (still held, joined live); then
        // row 0 restarts -- the flag clears and the fragment lands as a line
        // of its own, never glued to whatever scrolls off next.
        let mut t = tile();
        let row: Vec<Cell> = "abcdefgh".chars().map(cell).collect();
        t.apply(Record::ScrollOff {
            rows: vec![row],
            wrapped: vec![true],
        });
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
        let row: Vec<Cell> = "abcdefgh".chars().map(cell).collect();
        t.apply(Record::ScrollOff {
            rows: vec![row],
            wrapped: vec![true],
        });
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
                assert_eq!(l.cells.iter().map(|c| c.ch).collect::<String>(), "abcdefghi")
            }
            _ => panic!("a line"),
        }
        assert_eq!(prov[0].2, 8, "row 0 sits after the eight held cells");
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
        t.apply(Record::ScrollOff {
            rows: vec![vec![cell('a'), cell('b')], vec![cell('c')]],
            wrapped: vec![false, false],
        });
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
    fn record_order_a_zone_after_a_scrolloff_lands_in_the_right_block() {
        // stream order: two output lines scroll off, THEN a prompt zone opens,
        // THEN one more line scrolls off. The first two belong to the old block,
        // the third to the new prompt block (14.11.2 order guarantee).
        let mut t = tile();
        t.apply(Record::ScrollOff {
            rows: vec![vec![cell('1')], vec![cell('2')]],
            wrapped: vec![false, false],
        });
        assert_eq!(t.scrollback.open_block().items.len(), 2);
        t.apply(Record::Control(Control::Osc1936Raw {
            serial: 0,
            frame: b"\x1b]1936;v1;zone;k=prompt\x1b\\".to_vec(),
        }));
        // the zone cut froze the old block and opened a fresh one.
        t.apply(Record::ScrollOff {
            rows: vec![vec![cell('3')]],
            wrapped: vec![false],
        });
        assert_eq!(
            t.scrollback.open_block().items.len(),
            1,
            "the post-zone scroll-off is alone in the new block"
        );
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
        t.apply(Record::ScrollOff {
            rows: vec![vec![cell('a')], vec![cell('b')], vec![cell('c')]],
            wrapped: vec![false, false, false],
        });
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
        t.apply(Record::ScrollOff {
            wrapped: vec![false; rows.len()],
            rows,
        });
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

        t.apply(Record::ScrollOff {
            rows: vec![vec![cell('z')]],
            wrapped: vec![false],
        });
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

    /// What a cart paints: its ops, and the glyphs they draw.
    fn said(c: &Cartoon) -> (u64, Vec<u32>) {
        (cart_fingerprint(c), c.runs.iter().map(|g| g.glyph).collect())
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
            assert!(t.modal_key(0, c as u32, 0, 1), "{c:?} is the transcript's");
            if t.insp.is_none() {
                t.inspect();
            } else {
                act = t.inspect_key((0, c as u32, 0, 1), 5, sheet, gs);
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
                assert_eq!((t.frame.clone(), su), (frame, 0));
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
                t.insp = None;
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
                let i = t.insp.as_ref().expect("inspected");
                (said(&c), content, su, i.caret(), i.yank(&t.scrollback))
            };
            let was = look(&mut t);
            assert!(was.4.contains('\n') && was.4.contains("longer"), "premise: {:?}", was.4);
            let mut same = |t: &mut Tile, what: &str| assert_eq!(look(t), was, "{what}");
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
                let i = t.insp.as_mut().unwrap();
                i.toggle_select();
                assert_eq!(i.yank(&t.scrollback), String::from(ch), "row {r} column {c}");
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
            // Where the caret is painted, from the top of the whole text.
            let mut at = |t: &mut Tile| {
                let mut cart = Cartoon::new();
                let content = t.render(&mut cart, w, h, &mut gs, sheet, &mut su);
                let f = filled(&cart, normal);
                let i = t.insp.as_ref().unwrap();
                assert_eq!(f.len(), 1, "one caret: {f:?} at {:?}", i.caret());
                if i.yank(&t.scrollback).is_empty() {
                    assert!(f[0].2 > 2 * sheet.mark_w, "no bar of the insert mode: {f:?}");
                }
                assert!(f[0].1 >= 0 && f[0].1 + f[0].3 <= h as i32, "in view: {f:?}");
                content - h as i32 - su + f[0].1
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
            assert_eq!(t.insp.as_ref().unwrap().caret().0, 0, "all the way");
            assert!(up.len() > t.insp.as_ref().unwrap().row_count() + 10, "premise: rows of several lines");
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
            let i = t.insp.as_ref().unwrap();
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
        let i = t.insp.as_ref().unwrap();
        let gone = (0..i.row_count()).take_while(|&r| i.place(&t.scrollback, r).is_none()).count();
        assert!(gone > 2 && gone + 2 < i.row_count(), "premise: {gone} of {}", i.row_count());
        // No frame since: the key is the first to notice.
        press(&mut t, "j", sheet, &mut gs);
        assert_eq!(t.insp.as_ref().unwrap().caret(), (gone + 1, 0));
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
                (said(&c), su)
            };
            let mut type_in = |t: &mut Tile, s: &str| {
                press(t, s, sheet, &mut keys);
                assert!(t.insp.as_ref().unwrap().searching() == t.search(), "a history this short is one slice");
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
                assert_eq!(look(&mut t), was, "{text:?}");
            }
            // One accepted outlives the inspection.
            type_in(&mut t, "/line 7\r");
            let row = t.insp.as_ref().unwrap().caret().0;
            t.leave_inspection();
            assert!(!t.search(), "no reader, no search");
            type_in(&mut t, "\x1bn");
            assert_eq!(t.insp.as_ref().unwrap().caret().0, row);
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
        t.apply(Record::ScrollOff {
            rows: vec![vec![cell('x')]],
            wrapped: vec![false],
        });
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
            media: crate::inlinecache::InlineCache::new(DEFAULT_MAX_COST / 2),
            mode: ScreenMode::Normal,
            title: String::new(),
            fate: crate::chrome::Fate::Live,
            caret_on: true,
            exit: None,
            bell: false,
            pinned: false,
            insp: None,
            query: String::new(),
            mouse: Mouse::default(),
            held: HeldKey::default(),
            size: (0, 0),
            screen_pending: false,
            heights: VecDeque::new(),
            heights_width: 0,
            lay_w: NEVER_LAID,
            frame: Vec::new(),
            spans: SpanMap::new(),
            laid_last: 0,
            laid_lines_last: 0,
            live_laid: None,
            lane: false,
            lane_passes: 0,
            hold: vt::FrameHold::default(),
        }
    }

    fn push_history(t: &mut Tile, blocks: usize, lines_per_block: usize, ch: char) {
        for _ in 0..blocks {
            let rows: Vec<Vec<Cell>> = (0..lines_per_block)
                .map(|_| vec![cell(ch), cell(ch), cell(ch)])
                .collect();
            t.apply(Record::ScrollOff {
                wrapped: vec![false; rows.len()],
                rows,
            });
            // a zone cut freezes the open block and opens the next one
            t.apply(Record::Control(Control::Osc1936Raw {
                serial: 0,
                frame: b"\x1b]1936;v1;zone;k=output\x1b\\".to_vec(),
            }));
        }
    }

    /// The exact content height by the OLD method (every block laid out).
    fn full_height(t: &Tile, w: usize, gs: &mut GlyphSource, sheet: &Sheet) -> i32 {
        let mut total = sheet.block_gap;
        let frozen = t.scrollback.frozen_blocks();
        for (i, b) in frozen.iter().enumerate() {
            let next = frozen
                .get(i + 1)
                .map(|n| n.kind)
                .unwrap_or(t.scrollback.open_block().kind);
            let h = layout_block(b, w as i32, sheet, gs).height;
            total += h + if h == 0 { 0 } else { block_gap_between(b.kind, next, sheet) };
        }
        total += layout_block(t.scrollback.open_block(), w as i32, sheet, gs).height;
        // PL-4: the tail is the proportional live grid (its content rows laid
        // as logical lines), not rows*cell_h.
        let (live_b, _) = t.scrollback.live_block(
            t.grid.cells(),
            t.grid.dims().0,
            t.grid.content_rows(),
            t.grid.wrapped(),
            &t.spans,
        false,
        );
        total + layout_block(&live_b, w as i32, sheet, gs).height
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

        // Cold: every frozen block is laid out ONCE for its height (and the
        // blocks in view again, plus the open block).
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

        // Warm: only the open block and the (at most two) frozen blocks that
        // touch a 4-row view are laid out -- not the 200 in history.
        let warm = t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0);
        assert_eq!(warm, cold);
        assert!(
            t.laid_last <= 4,
            "warm render laid out {} blocks for a 4-row view",
            t.laid_last
        );
        // The transient in LINES: the in-view blocks (3 lines each) plus the
        // (empty) open block -- never the 600 lines of history.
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
        assert_eq!(t.heights.len(), 4);
        push_history(&mut t, 8, 2, 'b');
        assert_eq!(
            t.scrollback.frozen_blocks().len(),
            5,
            "the block cap evicted"
        );
        let got = t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0);
        assert_eq!(t.heights.len(), 5);
        let ids: Vec<u64> = t.scrollback.frozen_blocks().iter().map(|b| b.id).collect();
        let cached: Vec<u64> = t.heights.iter().map(|e| e.0).collect();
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
            serial: 0,
            frame: b"\x1b]1936;v1;zone;k=output\x1b\\".to_vec(),
        }));
        t.apply(Record::ScrollOff {
            rows: vec![vec![cell('a')], vec![cell('b')]],
            wrapped: vec![false, false],
        });
        t.apply(Record::Control(Control::Osc1936Raw {
            serial: 0,
            frame: b"\x1b]1936;v1;/zone\x1b\\".to_vec(),
        }));
        assert_eq!(t.scrollback.frozen_blocks().len(), 1);
        let mut cart = Cartoon::new();
        let (w, h) = ((20 * cw) as usize, (4 * ch) as usize);
        let before = t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0);
        assert_eq!(t.heights.len(), 1);
        assert_eq!(t.heights[0].1, None);
        // the floating exit mark: the open block is an empty Foreign one, so
        // the code lands on the frozen output block
        t.apply(Record::Control(Control::Osc1936Raw {
            serial: 0,
            frame: b"\x1b]1936;v1;mark;k=exit;code=2\x1b\\".to_vec(),
        }));
        assert_eq!(t.scrollback.frozen_blocks()[0].exit, Some(2));
        let after = t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0);
        assert_eq!(t.heights[0].1, Some(2), "the cache re-keyed on the exit");
        assert!(
            after > before,
            "the badge line grew the content ({after} > {before})"
        );
        assert_eq!(after, full_height(&t, w, &mut gs, &sheet));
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
            assert!(caret(&mut t, &mut su).0 >= t.frame.last().unwrap().1, "on the live grid's copy");
            assert_eq!(su, 0);
            let mut keys = GlyphSource::new_vendored(512);
            press(&mut t, "gg", &sheet, &mut keys);
            let (y, _) = caret(&mut t, &mut su);
            assert!(su > 0, "the view scrolled up: {su}");
            assert!((t.frame[0].1..t.frame[0].1 + t.frame[0].2).contains(&y), "in the oldest block");
            assert_eq!(y, 0, "its first line at the top");
            // A line at a time down: the view holds still while the caret can move in it.
            let top = su;
            press(&mut t, "j", &sheet, &mut keys);
            assert!(caret(&mut t, &mut su).0 > y);
            assert_eq!(su, top);
            press(&mut t, "G", &sheet, &mut keys);
            assert_eq!(caret(&mut t, &mut su).1, viewh, "down no further than the last line needs");
            // Scrolled away by anything else, the caret brings it back.
            su = i32::MAX;
            caret(&mut t, &mut su);
            assert!(su < top, "clamped, then followed: {su}");
        }
    }

    /// The objects of the open block's first line: the text of each, its type
    /// and its ref.
    fn row_objs(t: &Tile) -> Vec<String> {
        let b = t.scrollback.open_block();
        let Some(Item::Line(l)) = b.items.first() else {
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
        t.apply(Record::ScrollOff {
            rows: vec![vec![cs('p', 0), cs('q', 0)]],
            wrapped: vec![false],
        });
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
        assert_eq!(t.grid_run(0, 1).map(|(c, n, _)| (c, n)), Some((0, 3)));
        assert_eq!(t.grid_run_obj(0, 1), Some(("path", "/bin")));
        assert_eq!(t.grid_hit(15, 3, 10, 20), Some((0, 1)), "col 1 of the run");
        assert_eq!(t.grid_hit(45, 3, 10, 20), None, "the x after the close");

        // A zone-open freezes b0 (it has content) and opens b1; the row then
        // scrolls off INTO b1 carrying b0's obj: copied, and resolvable.
        t.apply(Record::Control(Control::Osc1936Raw {
            serial: 3,
            frame: b"\x1b]1936;v1;zone;k=prompt\x1b\\".to_vec(),
        }));
        assert_ne!(t.scrollback.open_block().id, b0, "the zone cut froze b0");
        t.apply(Record::ScrollOff {
            rows: vec![vec![
                cs('b', 1),
                cs('i', 1),
                cs('n', 1),
                cs(' ', 0),
                cs('x', 2),
            ]],
            wrapped: vec![false],
        });
        assert_eq!(
            row_objs(&t),
            ["bin -> path /bin"],
            "the obj was copied into the landing block"
        );
        assert_eq!(t.scrollback.open_block().objs.len(), 1);
        assert_eq!(
            t.scrollback.block_by_id(b0).map(|b| b.objs.len()),
            Some(1),
            "the source block keeps its own"
        );
    }

    #[test]
    fn grid_hit_inverts_a_proportional_click_to_the_run() {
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
        t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0);

        // The run's tail-relative rect is proportional (a real x-extent, one
        // laid line high), and its centre inverts back to (row 0, key 1).
        let (rx, ry, rw, rh) = t.grid_run_rect(0, 1, 8, 20).expect("the run has a rect");
        assert!(rw > 0 && rh > 0, "a non-empty proportional rect: {rw}x{rh}");
        let (cx, cy) = (rx + rw / 2, ry + rh / 2);
        assert_eq!(
            t.grid_hit(cx, cy, 8, 20),
            Some((0, 1)),
            "a click on 'bin' inverts to its run"
        );
        assert_eq!(
            t.grid_run_obj(0, 1),
            Some(("path", "/bin")),
            "the returned key resolves the obj"
        );
        // A click far right of every glyph, or below the trimmed tail, hits no
        // run (the proportional inverse finds no cell there).
        assert_eq!(t.grid_hit(w as i32 - 1, cy, 8, 20), None, "past the content");
        assert_eq!(t.grid_hit(cx, h as i32 - 1, 8, 20), None, "below the tail");

        // Alt-screen drops the cache -> grid_hit falls back to the mono grid
        // (the same (row, key) by cell), and grid_run_rect to the mono cell.
        t.apply(Record::Mode(ScreenMode::AltScreen));
        repaint_unchanged(&mut t);
        t.render(&mut cart, w, h, &mut gs, &sheet, &mut 0);
        assert_eq!(
            t.grid_hit(5, 5, 8, 20),
            Some((0, 1)),
            "alt-screen: mono hit on 'bin'"
        );
        assert_eq!(
            t.grid_run_rect(0, 1, 8, 20),
            Some((0, 0, 24, 20)),
            "alt-screen: the mono 3-cell rect"
        );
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

        // The keyboard path (cell spans) names each row's own object.
        assert_eq!(t.grid_run_obj(1, 1), Some(("pid", "200")));
        assert_eq!(t.grid_run_obj(0, 1), Some(("pid", "100")));

        let mut cart = Cartoon::new();
        let (cw, ch, _) = gs.mono_cell();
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
        let hit = t.grid_hit(x, y, cw, ch);
        let obj = hit.and_then(|(r, k)| t.grid_run_obj(r, k).map(|(a, b)| (r, a, b)));
        assert_eq!(
            obj,
            Some((1usize, "pid", "200")),
            "a click on row 1's pid opens row 1's object (hit {:?})",
            hit
        );
        // And row 1's run rect sits on row 1's laid line, not row 0's.
        let r0 = t.grid_run_rect(0, 1, cw, ch).expect("row 0 rect");
        let r1 = t.grid_run_rect(1, 1, cw, ch).expect("row 1 rect");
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
        t.apply(Record::ScrollOff {
            rows: vec![row("one", 2), row("", 0), row("two", 2)],
            wrapped: vec![false; 3],
        });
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
        let (cw, ch, _) = gs.mono_cell();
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
        let hit = t.grid_hit(x, y, cw, ch);
        let obj = hit.and_then(|(r, k)| t.grid_run_obj(r, k).map(|(a, b)| (r, a, b)));
        assert_eq!(
            obj,
            Some((1usize, "path", "/bb")),
            "a click on row 1's path opens /bb (hit {:?})",
            hit
        );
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
    /// an atlas id, which packing order owns) for a history tile in normal
    /// mode with a mark, and in alt-screen. Read off 69f71541 with the
    /// constants at 0; the I-5b paddings, inks and grounds must leave it.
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

    #[test]
    fn legacy_render_is_byte_identical_to_the_pre_i5b_tree() {
        let fp = render_fingerprint(&crate::layout::daylight_sheet(100));
        assert_eq!(fp, LEGACY_RENDER_FP, "legacy render drifted: got {fp:#018x}");
    }

    const LEGACY_RENDER_FP: u64 = 0xd8779c0d03c10697;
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
        t.apply(Record::ScrollOff {
            rows: vec![vec![cs('p', 0), cs('q', 0)]],
            wrapped: vec![false],
        });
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
        t.apply(Record::ScrollOff {
            rows: vec![vec![cs('b', 1), cs('i', 1), cs('n', 1)]],
            wrapped: vec![false],
        });
        assert_eq!(row_objs(&t), ["bin -> path /bin"]);
    }

    #[test]
    fn forgetting_the_history_ends_the_inspection_of_it() {
        let (mut t, ..) = seam_tile(12, 4, b"a\r\nb\r\nc\r\nd\r\ne\r\n$");
        t.inspect();
        t.forget_history();
        assert!(t.insp.is_none());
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
        let held = t.insp.as_ref().unwrap().cost();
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
        assert_eq!(t.insp.as_mut().unwrap().take_note(), None);
        assert_eq!(t.insp.as_ref().unwrap().yank(&t.scrollback).lines().next(), Some("output 0"));
        zones(&mut t, 12, 60);
        assert!(t.scrollback.blocks_dropped() > 2, "premise: the budget dropped the oldest");
        t.render(&mut Cartoon::new(), 400, 100, &mut gs, sheet, &mut su);
        let i = t.insp.as_mut().expect("still inspecting");
        assert_eq!(i.take_note(), Some(crate::inspect::Note::Expired));
        assert_eq!(i.selection(), None);
        assert_eq!(i.take_note(), None, "said once");
        // What is left still moves, and still ends where it did.
        press(&mut t, "G0", sheet, &mut gs);
        let last = t.insp.as_ref().unwrap().yank(&t.scrollback);
        press(&mut t, "gg", sheet, &mut gs);
        let first = t.insp.as_ref().unwrap().yank(&t.scrollback);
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
            let hits = |t: &Tile, gs: &mut GlyphSource| {
                let mut out: Vec<Placed> = Vec::new();
                for y in (0..h as i32).step_by(9) {
                    for x in (0..w as i32).step_by(9) {
                        if let Some(o) = t.obj_at(x, y, sheet, gs) {
                            if !out.contains(&o) {
                                out.push(o);
                            }
                        }
                    }
                }
                out
            };
            let live = hits(&t, &mut gs);
            assert!(live.len() > 4, "{live:?}");
            assert!(live.iter().any(|o| t.hit(centre(o.0).1).unwrap().0 == GRID_KEY), "some on the grid");
            assert!(live.iter().any(|o| t.hit(centre(o.0).1).unwrap().0 == u64::MAX), "some in the open block");
            press(&mut t, "\x1b", sheet, &mut gs);
            // The live screen goes on to something else, with a new open block.
            seam_step(&mut t, &mut p, &mut v, b"\x1b]1936;v1;/table\x1b\\\x1b]1936;v1;/zone\x1b\\");
            seam_step(&mut t, &mut p, &mut v, &b);
            t.render(&mut Cartoon::new(), w, h, &mut gs, sheet, &mut su);
            assert_eq!(hits(&t, &mut gs), live);
            // And each is where the caret stepping to it paints its mark.
            for back in 1..=28 {
                assert_eq!(press(&mut t, "[o", sheet, &mut gs), Act::Move(crate::inspect::Motion::PrevObject, 1));
                let mut cart = Cartoon::new();
                t.render(&mut cart, w, h, &mut gs, sheet, &mut su);
                let (r, ty, refv) = t.obj_at_caret(sheet, &mut gs).expect("on one");
                let n = if back <= 8 { 8 - back } else { 28 - back };
                assert_eq!((ty.as_str(), refv), ("path", alloc::format!("/f/{n}")), "{back}");
                let mark = (r.0, r.1 + r.3 - sheet.mark_w, r.2, sheet.mark_w);
                assert_eq!(filled(&cart, sheet.accent).iter().filter(|f| **f == mark).count(), 1, "{mark:?} {back}");
                let (x, y) = centre(r);
                assert_eq!(t.obj_at(x, y, sheet, &mut gs), Some((r, ty, alloc::format!("/f/{n}"))));
            }
            // From elsewhere on its row Enter means the row's first, unmarked.
            press(&mut t, "0", sheet, &mut gs);
            let mut cart = Cartoon::new();
            t.render(&mut cart, w, h, &mut gs, sheet, &mut su);
            let (r, _, refv) = t.obj_at_caret(sheet, &mut gs).expect("the row's");
            assert_eq!(refv, "/f/0");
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
            let now;
            let i = match &t.insp {
                Some(i) => i,
                None => {
                    now = t.freeze();
                    &now
                }
            };
            let sb = &t.scrollback;
            let at = (0..i.row_count()).rev().find_map(|r| {
                let col = i.text(sb, (r, 0), (r, 999)).chars().position(|c| c == ch)?;
                Some((r, col))
            });
            let (row, col) = at.unwrap_or_else(|| panic!("no {ch:?} there"));
            let (part, item, sub) = i.place(sb, row).unwrap();
            let laid = t.lay(i.block(sb, part).unwrap(), sheet, gs);
            let (x, y, w, h) = crate::extent::bounds(&laid, (item, sub), (col, col + 1), sheet, gs).unwrap();
            let key = i.key_of(sb, part).unwrap();
            let top = t.frame.iter().find(|f| f.0 == key).unwrap().1;
            (x + w / 2, top + y + h / 2)
        }

        /// The pointer moves, and the pass takes a drag there.
        fn go(&mut self, at: (i32, i32)) -> bool {
            self.t.pointer(at);
            self.wait(0)
        }

        fn wait(&mut self, ms: u64) -> bool {
            self.now += ms * MS;
            let went = self.t.drag(self.now, self.size.1 as i32, self.sheet, &mut self.gs);
            self.draw();
            went
        }

        fn down(&mut self) {
            self.t.press(self.now, self.size.1 as i32, self.sheet, &mut self.gs);
            self.draw();
        }

        fn up(&mut self) -> Release {
            let r = self.t.release(self.now, self.size.1 as i32, self.sheet, &mut self.gs);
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
            let i = self.t.insp.as_ref()?;
            i.selection().map(|(a, b)| i.text(&self.t.scrollback, a, b))
        }

        fn caret(&self) -> (usize, usize) {
            self.t.insp.as_ref().unwrap().caret()
        }

        fn note(&mut self) -> Option<Note> {
            self.t.insp.as_mut().unwrap().take_note()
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
            assert!(d.t.insp.is_none() && d.draw() == was, "a press alone does nothing");
            let slop = sheet.ipx(4);
            assert!(!d.go((b.0 + slop, b.1 - slop)) && d.t.insp.is_none(), "nor does a pointer that shakes");
            assert!(d.go(k));
            assert_eq!(d.picked().unwrap(), "bc def\nghi jk");
            assert_eq!(d.t.insp.as_ref().unwrap().mode(), crate::modeview::DisplayMode::Visual);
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
            assert!(d.t.insp.is_none(), "output goes on under a button held");
            d.go(h);
            assert_eq!(d.picked().unwrap(), "ef\ngh");
            assert_eq!((d.spot('e'), d.spot('h')), (e, h), "and it is back where it was pressed on");
            let i = d.t.insp.as_ref().unwrap();
            let (rows, cost) = (i.row_count(), i.cost());
            assert_eq!(i.text(&d.t.scrollback, (0, 0), (rows, 0)).trim_end(), "abc\ndef\nghi");
            assert!(cost > 0);
            d.up();
            d.t.leave_inspection();
            d.draw();
            d.spot('v');
            // A click leaves no trace of the view it did not need.
            let was = d.draw();
            let n = d.spot('n');
            assert_eq!(d.click(n), Release::Click(None));
            assert!(d.t.insp.is_none() && d.draw() == was);
        }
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

    #[test]
    fn a_click_places_the_readers_caret_and_only_the_readers() {
        for sheet in sheets().iter() {
            let mut d = Desk::new(sheet, 20, 6, (400, 300), b"abc def\r\nghi jkl\r\nmno");
            let was = d.draw();
            let k = d.spot('k');
            assert_eq!(d.click(k), Release::Click(None));
            assert!(d.t.insp.is_none() && d.draw() == was, "the keys stay the program's");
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
            let there = d.t.obj_at(y.0, y.1, sheet, &mut d.gs);
            assert_eq!(d.click(y), Release::Click(there));
            assert!(d.t.insp.is_none(), "the keys stay the program's");
            // Its menu came between: a press after that is a first one.
            d.down();
            assert_eq!(on(d.up()), "path /f/xyz");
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
            assert_eq!(d.t.insp.as_ref().unwrap().selection().unwrap().1, (last, 0));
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
        let from = d.t.insp.as_ref().unwrap().selection().unwrap().0;
        d.t.scrollback.set_max_cost(d.t.scrollback.stored_cost() / 2);
        assert!(d.t.scrollback.rows_dropped() as usize > from.0, "premise: its row went");
        d.draw();
        assert_eq!(d.picked(), None, "as with the keys");
        d.go((c.0 - 9, c.1));
        let gone = d.t.scrollback.rows_dropped() as usize;
        assert_eq!(d.t.insp.as_ref().unwrap().selection().unwrap().0, (gone, 0));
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
            assert!(d.t.insp.is_some(), "leaving is the session's to do");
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
        assert!(d.t.insp.as_ref().unwrap().selection().is_some(), "premise");
        assert_eq!((d.t.clip(Act::ClipCopy, true, true), d.note()), (None, Some(Note::TooMuch)));
        assert!(d.t.insp.as_ref().unwrap().selection().is_some());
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
            let i = d.t.insp.as_ref().unwrap();
            let (sb, n) = (&d.t.scrollback, i.row_count());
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
        let i = d.t.insp.as_ref().unwrap();
        assert!(!i.app && i.object(&d.t.scrollback).is_some(), "the shell's last frame");
        d.t.leave_inspection();
        seam_send(&mut d.t, paint);
        d.draw();
        d.t.inspect();
        let i = d.t.insp.as_ref().unwrap();
        assert!(i.app);
        assert_eq!(i.yank(&d.t.scrollback), "menu");
        assert_eq!(i.object(&d.t.scrollback), None);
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
        assert!(!d.go((100, 100)) && d.t.insp.is_none());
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
                assert_eq!(d.t.insp.as_ref().unwrap().asking(), None);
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
            ("entering", |d| d.t.inspect()),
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
            let (t, gs) = (&d.t, &mut d.gs);
            let i = t.insp.as_ref().unwrap();
            let mut gaps = 0;
            for f in t.frame.windows(2) {
                let (end, next) = (f[0].1 + f[0].2, f[1].1);
                if f[0].2 == 0 || f[1].2 == 0 || next - end < 3 {
                    continue;
                }
                let mut at = |y: i32| {
                    let lay = |b: &Block, gs: &mut GlyphSource| t.lay(b, sheet, gs);
                    i.pos_at(&t.scrollback, &t.frame, (0, y), sheet, gs, lay).unwrap().0
                };
                assert_eq!((at(end), at(next - 1)), (at(end - 1), at(next)));
                assert_ne!(at(end), at(next));
                gaps += 1;
            }
            assert!(gaps > 2, "{:?}", t.frame);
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
            let (t, gs) = (&d.t, &mut d.gs);
            let (i, sb) = (t.insp.as_ref().unwrap(), &t.scrollback);
            let mut seen = 0;
            for row in 0..i.row_count() {
                let (part, item, sub) = i.place(sb, row).unwrap();
                let laid = t.lay(i.block(sb, part).unwrap(), sheet, gs);
                let key = i.key_of(sb, part).unwrap();
                let top = t.frame.iter().find(|f| f.0 == key).unwrap().1;
                let len = i.text(sb, (row, 0), (row, 999)).chars().count();
                for n in 0..laid.lines.len() {
                    let l = &laid.lines[n];
                    if (l.src_item, crate::extent::sub_of(l)) != (item, sub) {
                        continue;
                    }
                    for col in 0..=len {
                        let Some(s) = crate::extent::span_on(&laid, n, col, col + 1, sheet, gs) else {
                            continue;
                        };
                        for (x, y) in [(s.x, s.y), (s.x + s.w - 1, s.y + s.h - 1)] {
                            let lay = |b: &Block, gs: &mut GlyphSource| t.lay(b, sheet, gs);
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
        assert!(t.shown(GRID_KEY).unwrap().styles.iter().all(|s| s.fg != old.fg));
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
            t.apply(Record::ScrollOff {
                rows: vec![vec![cs(ch, serial + 2)]],
                wrapped: vec![false],
            });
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
        t.apply(Record::ScrollOff {
            rows: vec![vec![cs('h'), cs('i')]],
            wrapped: vec![false],
        });
        t.apply(Record::Control(Control::ScreenErased));
        assert!(t.pinned, "the clear pinned the view against its history");
        t.forget_history();
        assert!(!t.pinned, "the pin goes with the history it pinned against");
        assert!(t.scrollback.frozen_blocks().is_empty());
        assert!(t.scrollback.open_block().items.is_empty());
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
        v.resize(cols, rows);
        let mut out = Vec::new();
        p.drain_pending(v, &mut out);
        p.resized(v, &mut out);
        out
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

    fn whole(t: &Tile) -> String {
        let i = t.insp.as_ref().unwrap();
        i.text(&t.scrollback, (0, 0), (i.row_count(), 0))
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
                    while t.insp.as_ref().unwrap().searching() {
                        t.search();
                    }
                    let i = t.insp.as_mut().unwrap();
                    assert_ne!(i.take_note(), Some(Note::NoMatch), "{text:?} in {cols}x{rows}");
                    assert_eq!(i.caret().0, at, "{text:?} in {cols}x{rows}");
                }
                // By characters: one key a glyph, both its columns the caret's.
                press(&mut t, "gg0", sheet, &mut gs);
                let mut wide = Vec::new();
                for _ in 0..3 {
                    let i = t.insp.as_ref().unwrap();
                    let (a, b) = i.caret_cols(&t.scrollback);
                    wide.push(i.text(&t.scrollback, (0, a), (0, b - 1)));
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
        while t.insp.as_ref().unwrap().searching() {
            t.search();
        }
        assert_eq!(t.insp.as_ref().unwrap().caret(), (0, 12), "the accent takes no column, the syllable two");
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
        !t.modal_key(key.0, key.1, key.2, key.3) && crate::input::map_key(key.0, key.1, key.2, key.3).is_some()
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
            let i = t.insp.as_mut().unwrap();
            i.go_row(&t.scrollback, 1);
            for (m, want) in [(Motion::NextObject, ["/a", "/b", "/c"]), (Motion::PrevObject, ["/c", "/b", "/a"])] {
                for (k, name) in want.iter().enumerate() {
                    if k > 0 {
                        i.go(&t.scrollback, m, 1);
                    }
                    assert_eq!(i.object(&t.scrollback).map(|o| o.3), Some(*name), "{cols} columns, {m:?}");
                    assert!(i.on_objects_start(&t.scrollback));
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
                let was = d.t.insp.as_ref().unwrap().selection();
                assert!(was.is_some(), "premise");
                assert_eq!(d.t.clip(Act::ClipCopy, true, true), Some(Clip::Copy(b"bc ".to_vec())));
                assert_eq!(d.t.insp.as_ref().unwrap().selection(), None, "it goes with the copy");
                if then == "up" {
                    // The copy's own key comes up.
                    let mut gs = GlyphSource::new_vendored(512);
                    d.t.inspect_key((21, 'y' as u32, 0, 0), 1, sheet, &mut gs);
                } else {
                    d.keys(then);
                }
                let now = d.t.insp.as_ref().unwrap().selection();
                let i = d.t.insp.as_mut().unwrap();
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
            let p = i.pos_at(&t, &frame, at, sheet, &mut gs, |b, gs| layout_block(b, 400, sheet, gs)).unwrap();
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
    fn forget_history_keeps_an_image_not_yet_captioned() {
        // `view` uploads first and captions after: an image no object names
        // yet is not history.
        let mut t = daylight_tile(40, 2);
        t.apply(osc(1, "zone;k=output"));
        assert!(t.place_image(0xd, 1, 1, vec![1]));
        t.forget_history();
        assert!(t.media.contains(0xd));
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

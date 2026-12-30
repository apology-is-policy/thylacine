// The transcript model (HALCYON.md section 13.3): store semantics, derive
// pixels. A bounded deque of BLOCKS -- one per shell zone cycle (prompt /
// output; un-zoned foreign bytes coalesce into anonymous blocks) -- each
// holding line-discipline-resolved CELLS styled by the SGR pen (the vt
// crate's SgrPen: one SGR machinery, two consumers -- 13.4b) plus the
// Beacon span state (em / obj / hdr) and captured TABLES. Pixels are never
// stored; layout is a later, pure pass over frozen blocks.
//
// The feed is a byte STREAM: chunk boundaries fall anywhere, so feed()
// holds back an incomplete trailing escape (bounded by the wire caps) and
// carries partial UTF-8 across calls -- feeding a stream byte-by-byte
// yields the identical structure to feeding it whole (the determinism
// property the tests pin).
//
// Row-addressed control (CUP/CUU/CUD/ED/scroll/DECSTBM/alt-screen) is
// foreign-FULLSCREEN intent in a flowed transcript (13.4b): it paints
// nothing here and latches `raw_vt_intent` -- the pane-class flip that
// consumes it lands with the raw-VT pane (H-3); the alt-screen switch is
// the primary trigger.
//
// Deviations from the 13.3 sketch, deliberate (recorded at the chunk):
//   - Selection addressing is (block, line, col) over CELLS, not
//     (block, run, byte): the line discipline is column-based (\r
//     overwrite, tabs, EL), so cells are the honest unit; runs derive at
//     layout by grouping adjacent same-style cells.
//   - Beacon spans auto-close at a block boundary (a program dying with
//     an open `em` must not restyle the next prompt); the SGR pen
//     PERSISTS across blocks (terminal semantics).

use alloc::borrow::Cow;
use alloc::collections::BTreeMap;
use alloc::collections::BTreeSet;
use alloc::collections::vec_deque::{self, VecDeque};
use alloc::rc::Rc;
use alloc::string::String;
use alloc::vec::Vec;

use beacon::wire::{self, Event, Op};
use vt::{Palette, SgrPen};

pub const EM_NONE: u8 = 0;
pub const EM_EMPH: u8 = 1;
pub const EM_STRONG: u8 = 2;
pub const EM_DIM: u8 = 3;
pub const EM_CODE: u8 = 4;

/// The `hdr` byte packs the level (bits 0-1, 0-3) with the heading's ROLE
/// (BEACON.md 12.2 `class=title`, bit 2): a title page's heading -- the
/// herald that opens a splash/welcome -- which the stylesheet sets apart
/// from a section heading (HALCYON-COMPOSITION 3, the title-page pattern).
/// One byte because the tag rides the 16-byte span slot, which has no spare
/// byte; a `Style` keeps only these three bits (`HDR_MASK`).
pub const HDR_TITLE: u8 = 0x04;
pub const HDR_MASK: u8 = 0x07;

#[inline]
pub fn hdr_level(hdr: u8) -> u8 {
    hdr & 0x03
}

#[inline]
pub fn hdr_is_title(hdr: u8) -> bool {
    hdr & HDR_TITLE != 0
}

// The span-tag packing for a frame-fed tile (KT-1: the tile's transcript
// sees the Beacon FRAMES but never the text -- the text arrives as grid
// cells, tagged with the serial of the last frame before them). The console's
// byte-fed parser builds tables, pre blocks and rules from the stream; a
// tile has to REBUILD them from the cells, so the tag carries the structure
// each cell was written inside. The `em` byte: bits 0-2 the EM_* class, then
// the structure bits; the `hdr` byte: the HDR_MASK bits, then the table
// column (bits 3-6, 0-15), then TAG_ASIDE (bit 7). A `Style` keeps only the
// class / the HDR_MASK bits (`tag_style_em` / `tag_style_hdr`).
pub const TAG_EM_MASK: u8 = 0x07;
/// Written inside a `pre` block.
pub const TAG_PRE: u8 = 0x08;
/// Written inside a table cell (the column rides the hdr byte).
pub const TAG_CELL: u8 = 0x10;
/// The frame this cell follows was a `rule`: a rule precedes the line.
pub const TAG_RULE: u8 = 0x20;
/// The cell belongs to a table's header row.
pub const TAG_ROW_HDR: u8 = 0x40;
/// Written inside a PROMPT zone. Carried on the tag rather than looked up
/// through the tag's block: an empty zone-less block is dropped at the zone
/// cut and its id REUSED by the prompt block that follows (`freeze_open`),
/// so a block lookup would class a zone-less document (the welcome) as the
/// prompt that came after it.
pub const TAG_PROMPT: u8 = 0x80;
/// Written inside an `aside`: the `hdr` byte's bit 7, since the `em` byte has
/// no bit left.
pub const TAG_ASIDE: u8 = 0x80;

#[inline]
pub fn tag_style_em(em: u8) -> u8 {
    em & TAG_EM_MASK
}

#[inline]
pub fn tag_style_hdr(hdr: u8) -> u8 {
    hdr & HDR_MASK
}

#[inline]
pub fn tag_col(hdr: u8) -> usize {
    ((hdr >> 3) & 0x0F) as usize
}

/// One resolved cell style. `obj` is 0 = none, else index+1 into the
/// block's obj table; `em` is an EM_* class; `hdr` a heading level (0-3)
/// packed with the title flag (`hdr_level` / `hdr_is_title`).
#[derive(Clone, Copy, PartialEq)]
pub struct Style {
    pub fg: u32,
    pub bg: u32,
    pub attrs: u8,
    pub em: u8,
    pub obj: u16,
    pub hdr: u8,
}

impl Style {
    /// A Beacon annotation of any kind: the mark of DOCUMENT content (the
    /// producer spoke Beacon), as opposed to raw terminal bytes.
    #[inline]
    pub fn annotated(&self) -> bool {
        self.em != 0 || self.obj != 0 || self.hdr != 0
    }
}

/// How a line renders (HALCYON 14.13 + HALCYON-VISUAL 7/9, the operator's
/// sc3 ruling): PROMPT lines are the shell's own (proportional, the prompt
/// size); DOC lines are Beacon-structured content (proportional prose with
/// mono islands); RAW lines are a program's un-annotated terminal bytes --
/// "preformatted output, terminal content" -- set in the mono island. A
/// frozen block's lines INHERIT the block's class (`Block::class`); the live
/// grid block, which straddles zones, stamps each line from its source zone.
#[derive(Clone, Copy, PartialEq, Eq, Debug, Default)]
pub enum LineClass {
    #[default]
    Inherit,
    Prompt,
    Doc,
    Raw,
}

/// A presented object (BEACON.md 12.2 `obj`): `ty` is the type token,
/// `refv` the canonical ref (`ref` is a keyword). A clone shares the text: the
/// live tail has one of each object on the screen in every frame.
#[derive(Clone, Default)]
pub struct Obj {
    pub ty: Rc<str>,
    pub refv: Rc<str>,
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum BlockKind {
    Prompt,
    Output,
    Foreign,
}

#[derive(Clone, Copy)]
pub struct TCell {
    pub ch: char,
    pub style: u16,
    /// A terminal's column that nothing was printed in for itself
    /// (`vt::no_text`): laid as the blank it is, and no part of the text.
    pub rest: bool,
}

#[derive(Clone)]
pub struct Line {
    pub cells: Vec<TCell>,
    pub class: LineClass,
    /// The `pre` or `aside` the line was written inside, 0 outside both: the
    /// open frame's serial in a tile, a count in a byte-fed transcript. A
    /// blank grid row carries no tag, so it splits a tile's rebuilt block;
    /// the parts share this, and layout frames them as one.
    pub episode: u32,
}

impl Line {
    pub fn plain(cells: Vec<TCell>) -> Line {
        Line::framed(cells, 0)
    }

    pub fn framed(cells: Vec<TCell>, episode: u32) -> Line {
        Line {
            cells,
            class: LineClass::Inherit,
            episode,
        }
    }
}

/// A captured Beacon table: `cols` holds the alignment spec bytes
/// (b'l'/b'r'/b'c'), `rows` -> cells -> styled content. Inter-cell padding
/// (the plain realization) is dropped -- rich layout re-derives geometry.
#[derive(Clone)]
pub struct TableModel {
    pub cols: Vec<u8>,
    pub hdr: bool,
    pub rows: Vec<Vec<Vec<TCell>>>,
    /// Per row, each cell's START COLUMN in the row's source line: the
    /// grid column of a rebuilt row (the padding between cells is dropped
    /// from `rows`, so the cells alone cannot say where they sat), the
    /// plain-realization offset (cells joined by two spaces) of a byte-fed
    /// row. A laid cell run carries it as its `src_col`, so a click on a
    /// table row inverts to the grid cell it came from.
    pub starts: Vec<Vec<usize>>,
    /// The frame serial of the `table` open that produced this model in a
    /// frame-fed tile (0 for the console's byte-fed parser): the identity a
    /// later row of the SAME table joins on when its rows arrive one at a
    /// time (scroll-off) or all at once (the live grid).
    pub src: u32,
}

/// The plain realization's cell offsets for a byte-fed table row (cells
/// joined by two spaces).
fn plain_starts(row: &[Vec<TCell>]) -> Vec<usize> {
    let mut out = Vec::with_capacity(row.len());
    let mut off = 0usize;
    for c in row.iter() {
        out.push(off);
        off += c.len() + 2;
    }
    out
}

#[derive(Clone)]
pub enum Item {
    Line(Line),
    Table(TableModel),
    Rule,
    /// PL-1b: a Beacon `pre` block (BEACON.md 100/370) -- preformatted lines
    /// laid MONO + verbatim (no word-wrap, no space-collapse), set apart by
    /// its own ground + a leading gutter rule (HALCYON.md 110-113). Each line
    /// is a `Line` so an inline `em`/`obj` run inside the block keeps its span;
    /// the block forces mono regardless of a run's annotation.
    Pre(Vec<Line>),
    /// I-47 inline media (the `view` inline path A): a decoded ARGB raster,
    /// `w`-tight rows, placed as its own transcript item. Layout letterboxes it
    /// to the block width (resampling into a `cartoon::Blob`) and reflows it
    /// like any other item; `paint_block` blits it via `cartoon::Op::Image`.
    /// The bytes arrive out of band (a bounded write on the per-pane control
    /// endpoint), never down the pts -- see HALCYON.md 14.7.
    Image { w: u32, h: u32, argb: Vec<u32> },
}

impl Item {
    /// The rows this item contributes to an inspected view
    /// (`inspect::Inspection`): a table one per row, a `pre` one per line, a
    /// rule none, any other item one. The transcript counts the rows it drops
    /// by the same rule.
    pub fn flat_rows(&self) -> usize {
        match self {
            Item::Table(t) => t.rows.len(),
            Item::Pre(lines) => lines.len(),
            Item::Rule => 0,
            Item::Line(_) | Item::Image { .. } => 1,
        }
    }
}

/// One piece of a zone. Its lists have counts of their own: a still copy of the history
/// shares them, and what changes no more than the fields beside them copies no list.
#[derive(Clone)]
pub struct Block {
    /// Stable identity for layout caching (survives freeze; never reused).
    pub id: u64,
    pub kind: BlockKind,
    /// True when this block continues an over-long predecessor (the
    /// per-block line cap froze it mid-zone).
    pub continuation: bool,
    pub exit: Option<i64>,
    /// H-3d: the command this OUTPUT block ran -- ut's `mark k=cmd`, the
    /// zone's first child (BEACON.md 12.2); None for a prompt / foreign
    /// block, or an output zone from a shell that does not mark.
    pub cmd: Option<Rc<str>>,
    pub items: Rc<Vec<Item>>,
    pub styles: Rc<Vec<Style>>,
    pub objs: Rc<Vec<Obj>>,
    /// Approximate stored size, for the content budget.
    pub cost: usize,
    /// This block's OWN zone carried an annotation (an em / obj / hdr on a
    /// style its own rows or bytes interned). NOT the styles table: a row
    /// of an OLDER zone scrolling off the grid while this block is open
    /// interns its styles here (it must render), and a styles scan would
    /// let that foreign row re-class this zone as a document -- a plain
    /// `cat` after an annotated `ls` rendered as prose on the 17-row grid
    /// of a 2.0 tile, where every row scrolls off within a command.
    pub annotated_own: bool,
    /// A tile's block: its rows come from the grid, and a row may land here
    /// that is another zone's.
    pub from_cells: bool,
    /// Counts every change that a frozen block takes: rows that leave the
    /// screen after their zone has ended, an exit that comes late, a class
    /// that a later part of the zone decides. Whoever keeps something that was
    /// laid from the block keeps this with it.
    pub rev: u32,
    /// The lines that landed here after the freeze.
    pub late: u32,
    /// The badges of failed commands that have no block of their own to stand
    /// in, each with the item it stands before: in the live screen's block
    /// (`live_block`) of those whose rows are still there, in a block of the
    /// history of those whose own block was forgotten.
    pub badges: Vec<(usize, i64)>,
    /// The live screen's block alone: the zone of its first line. A zone
    /// before it has no row on the screen any more.
    pub first_zone: Option<u64>,
}

impl Block {
    fn new(id: u64, kind: BlockKind) -> Block {
        Block {
            id,
            kind,
            continuation: false,
            exit: None,
            cmd: None,
            items: Rc::default(),
            styles: Rc::default(),
            objs: Rc::default(),
            cost: 0,
            annotated_own: false,
            from_cells: false,
            rev: 0,
            late: 0,
            badges: Vec::new(),
            first_zone: None,
        }
    }

    /// A block that is made to be laid and never kept: a line being written,
    /// the live screen.
    pub(crate) fn passing(kind: BlockKind, items: Vec<Item>, styles: Vec<Style>, objs: Vec<Obj>, annotated_own: bool) -> Block {
        let (items, styles, objs) = (items.into(), styles.into(), objs.into());
        Block { items, styles, objs, annotated_own, ..Block::new(u64::MAX, kind) }
    }

    /// One that shares no list with this.
    fn copy(&self) -> Block {
        let mut b = self.clone();
        b.own_lists();
        b
    }

    /// The bytes of the lists that `these` says yes to, by how many blocks have one. An
    /// object's texts are shared by every copy of it.
    fn lists_bytes(&self, these: fn(usize) -> bool) -> usize {
        fn of<T>(list: &Rc<Vec<T>>, these: fn(usize) -> bool, bytes: impl FnOnce() -> usize) -> usize {
            if these(Rc::strong_count(list)) { SHARED_LIST + bytes() } else { 0 }
        }
        of(&self.items, these, || self.text_bytes())
            + of(&self.styles, these, || core::mem::size_of_val(&self.styles[..]))
            + of(&self.objs, these, || core::mem::size_of_val(&self.objs[..]))
    }

    /// Make the lists this block's own, to change them: the bytes that a still copy is left
    /// alone with.
    fn own_lists(&mut self) -> usize {
        let theirs = self.lists_bytes(|n| n > 1);
        Rc::make_mut(&mut self.items);
        Rc::make_mut(&mut self.styles);
        Rc::make_mut(&mut self.objs);
        theirs
    }

    /// The bytes of a block without its lists.
    fn marks_bytes(&self) -> usize {
        MARKS + core::mem::size_of_val(&self.badges[..])
    }

    /// Every resolved colour that is one of `old`'s becomes `new`'s.
    pub fn remap_palette(&mut self, old: Palette, new: Palette) {
        for st in Rc::make_mut(&mut self.styles).iter_mut() {
            st.fg = vt::remap_color(old, new, st.fg);
            st.bg = vt::remap_color(old, new, st.bg);
        }
    }

    /// What a copy of the block takes: what the budget charges for an ended one,
    /// counted from what is in it.
    pub fn footprint(&self) -> usize {
        BLOCK_OVERHEAD + core::mem::size_of_val(&self.styles[..]) + retained_cost(self) + self.text_bytes()
    }

    fn text_bytes(&self) -> usize {
        let text = |c: &[TCell]| core::mem::size_of_val(c);
        let items = self.items.iter().map(|it| match it {
            Item::Line(l) => ITEM_OVERHEAD + text(&l.cells),
            Item::Pre(lines) => {
                let lines = lines.iter().map(|l| ITEM_OVERHEAD + text(&l.cells));
                core::mem::size_of::<Line>() + HEAP_BLOCK + lines.sum::<usize>()
            }
            Item::Table(t) => {
                let rows = t.rows.iter().map(|r| ITEM_OVERHEAD + r.iter().map(|c| CELL_OVERHEAD + text(c)).sum::<usize>());
                TABLE_OVERHEAD + rows.sum::<usize>()
            }
            Item::Rule => ITEM_OVERHEAD,
            Item::Image { argb, .. } => ITEM_OVERHEAD + core::mem::size_of_val(&argb[..]),
        });
        items.sum()
    }

    /// The badge that the block's command earned: a failure's code.
    pub fn failed(&self) -> Option<i64> {
        self.exit.filter(|&code| code != 0)
    }

    fn intern(&mut self, s: Style) -> u16 {
        // Hot tail first; bounded linear scan (an adversarial truecolor
        // stream would otherwise mint a style per char: memory + O(n^2)).
        // Past the cap, degrade to the last style -- wrong color, never
        // unbounded.
        if self.styles.last() == Some(&s) || self.styles.len() >= MAX_STYLES_PER_BLOCK {
            return (self.styles.len() - 1) as u16;
        }
        if let Some(i) = self.styles.iter().position(|st| *st == s) {
            return i as u16;
        }
        Rc::make_mut(&mut self.styles).push(s);
        (self.styles.len() - 1) as u16
    }

    fn has_content(&self) -> bool {
        !self.items.is_empty() || self.exit.is_some() || !self.badges.is_empty()
    }

    /// The rows of text this block has (`Item::flat_rows`).
    pub fn flat_rows(&self) -> usize {
        self.items.iter().map(Item::flat_rows).sum()
    }

    /// Any Beacon structure at all: an annotated style, or a table / rule /
    /// pre item. A block with none is a program's raw terminal output. In a
    /// tile the frames say it (`annotate_open`, and `freeze_open` for a rule that
    /// waits), and an item says nothing: a command that Super+K forgot may have
    /// left its table on the screen, and the program that runs now is not a
    /// document for it.
    pub fn annotated(&self) -> bool {
        self.annotated_own || (!self.from_cells && self.items.iter().any(|it| !matches!(it, Item::Line(_))))
    }

    /// The class every `Inherit` line of this block renders as: a prompt
    /// zone is the shell's prompt; a block that carries any Beacon structure
    /// is a document; a block with none is raw terminal content. Decided per
    /// ZONE (not per line) so a Beacon program's un-annotated prose lines
    /// stay prose; the one transient is a live block whose first annotation
    /// has not arrived yet, which re-lays as a document when it does.
    pub fn class(&self) -> LineClass {
        if self.kind == BlockKind::Prompt {
            LineClass::Prompt
        } else if self.annotated() {
            LineClass::Doc
        } else {
            LineClass::Raw
        }
    }
}

/// What a forget keeps of a block the live screen names (HALCYON 14.13): the
/// block with no items, no styles and no objects -- its kind and its class,
/// latched, since the items that decided the class go -- and the named objects
/// alone, by index. Nothing of it is laid out or selected.
struct Husk {
    block: Block,
    /// (obj idx+1, the object), ascending.
    objs: Vec<(u16, Obj)>,
}

impl Husk {
    fn of(b: &Block, named: &BTreeSet<(u64, u16)>) -> Husk {
        let mut objs = Vec::new();
        for &(_, o) in named.range((b.id, 1)..=(b.id, u16::MAX)) {
            if let Some(slot) = b.objs.get(o as usize - 1) {
                objs.push((o, slot.clone()));
            }
        }
        let mut block = Block::new(b.id, b.kind);
        block.continuation = b.continuation;
        block.annotated_own = b.annotated();
        Husk::charged(block, objs)
    }

    /// Kept again by a later forget: only what the live screen names now.
    fn keep_named(mut self, named: &BTreeSet<(u64, u16)>) -> Husk {
        let id = self.block.id;
        self.objs.retain(|(o, _)| named.contains(&(id, *o)));
        Husk::charged(self.block, self.objs)
    }

    /// A husk costs the block it is and each kept object's entry and text.
    fn charged(mut block: Block, objs: Vec<(u16, Obj)>) -> Husk {
        block.cost = HUSK_OVERHEAD
            + objs
                .iter()
                .map(|(_, o)| core::mem::size_of::<(u16, Obj)>() + 2 * HEAP_BLOCK + o.ty.len() + o.refv.len())
                .sum::<usize>();
        Husk { block, objs }
    }

    fn obj(&self, obj: u16) -> Option<&Obj> {
        let i = self.objs.binary_search_by_key(&obj, |(o, _)| *o).ok()?;
        Some(&self.objs[i].1)
    }
}

/// What a block with no items still holds against the budget: the charges
/// its obj and cmd-mark sites made (its styles are charged at the freeze).
fn retained_cost(b: &Block) -> usize {
    b.objs
        .iter()
        .map(|o| OBJ_OVERHEAD + o.ty.len() + o.refv.len())
        .sum::<usize>()
        + b.cmd.as_ref().map_or(0, |c| c.len())
}

/// H-4d: the span state a tile's cell was written under -- the block that
/// was open (its obj table is the one `obj` indexes), the obj (idx+1; 0 =
/// none), em, hdr. A cell reaches it through its `vt::Cell.span` serial and
/// the tile's `SpanMap`.
#[derive(Clone, Copy, PartialEq, Eq, Debug, Default)]
pub struct SpanTag {
    pub block: u64,
    pub obj: u16,
    pub em: u8,
    pub hdr: u8,
}

/// The ring holds the last `SPAN_MAP_ENTRIES` frames' tags, validated by
/// the full serial (a serial that fell off resolves to no span). A cell
/// keeps its serial while it stays on the grid, so the bound is reached
/// only by more frames written OVER a still-visible cell than the ring
/// holds without it scrolling off -- a repainting TUI, which lives on the
/// alt screen where no span is read.
pub const SPAN_MAP_ENTRIES: usize = 8192;

/// One ring slot: the serial and its tag packed into 16 bytes (block 8,
/// serial 4, obj 2, em 1, hdr 1) -- the tuple `(u32, SpanTag)` padded to
/// 24. Pinned by `span_slot_is_16_bytes`.
#[derive(Clone, Copy, Default)]
struct SpanSlot {
    block: u64,
    serial: u32,
    obj: u16,
    em: u8,
    hdr: u8,
}

/// The ring's live footprint per rich tile (the H-arc round-1 audit, B-F4:
/// a fixed cost OUTSIDE `SESSION_SCROLLBACK_BUDGET`, bounded by the pane
/// count -- `MAX_PANES` x 128 KiB -- and recorded in the I-32 accounting
/// rather than charged to the history it would otherwise evict).
pub const SPAN_MAP_BYTES: usize = SPAN_MAP_ENTRIES * core::mem::size_of::<SpanSlot>();

/// serial (`vt::Cell.span`) -> the span state after feeding that frame.
/// The producer stamps cells with the serial of the last Beacon frame it
/// forwarded (parser-free, R5); the consumer, feeding the same frames in
/// order, notes the state after each -- so a cell knows its presentation
/// however late it scrolls off, and across the grid's zone straddle.
/// Allocated on the FIRST note: a plain tile (no Beacon frame ever) costs
/// nothing; a rich one `SPAN_MAP_BYTES` once.
pub struct SpanMap {
    ring: Vec<SpanSlot>,
}

impl Default for SpanMap {
    fn default() -> SpanMap {
        SpanMap::new()
    }
}

impl SpanMap {
    pub fn new() -> SpanMap {
        SpanMap { ring: Vec::new() }
    }

    /// The ring's heap footprint: 0 until the first frame, then `SPAN_MAP_BYTES`.
    pub fn bytes(&self) -> usize {
        self.ring.len() * core::mem::size_of::<SpanSlot>()
    }

    /// Record the state after frame `serial` (0 = no frame; ignored).
    pub fn note(&mut self, serial: u32, tag: SpanTag) {
        if serial == 0 {
            return;
        }
        if self.ring.is_empty() {
            self.ring = alloc::vec![SpanSlot::default(); SPAN_MAP_ENTRIES];
        }
        let i = serial as usize % SPAN_MAP_ENTRIES;
        self.ring[i] = SpanSlot {
            block: tag.block,
            serial,
            obj: tag.obj,
            em: tag.em,
            hdr: tag.hdr,
        };
    }

    /// Text was written behind frame `at` and before the next one: a rule ended there, whatever was
    /// noted since, up to `last`. The frames of a line may arrive before its cells.
    pub fn end_rule(&mut self, at: u32, last: u32) {
        for serial in (at..last).map(|s| s + 1).take(self.ring.len()) {
            let slot = &mut self.ring[serial as usize % SPAN_MAP_ENTRIES];
            if slot.serial == serial {
                slot.em &= !TAG_RULE;
            }
        }
    }

    /// Every `(block, obj)` a live serial resolves to -- all a cell on the
    /// grid, or on the screen the producer holds behind an alt screen, can
    /// name (obj 0: the block alone, for its class). What a forget keeps.
    pub fn named(&self) -> BTreeSet<(u64, u16)> {
        self.ring
            .iter()
            .filter(|e| e.serial != 0)
            .map(|e| (e.block, e.obj))
            .collect()
    }

    /// The state a cell stamped `serial` was written under.
    pub fn get(&self, serial: u32) -> Option<SpanTag> {
        if serial == 0 || self.ring.is_empty() {
            return None;
        }
        let e = self.ring[serial as usize % SPAN_MAP_ENTRIES];
        if e.serial == serial {
            Some(SpanTag {
                block: e.block,
                obj: e.obj,
                em: e.em,
                hdr: e.hdr,
            })
        } else {
            None
        }
    }
}

// --- the feed-side scanners ------------------------------------------------

/// The OSC body bound (aurora's `osc_buf` size): an oversize body is dropped
/// whole at its terminator.
const OSC_MAX: usize = 256;

/// Percent-decode a `file:` URL path (H-3d, OSC 7): `%XX` pairs decode; a
/// malformed escape, a control byte (raw or decoded), or invalid UTF-8
/// rejects the whole report -- a path is never half-decoded.
fn pct_decode_path(raw: &[u8]) -> Option<String> {
    let mut out: Vec<u8> = Vec::with_capacity(raw.len());
    let mut i = 0;
    while i < raw.len() {
        let b = raw[i];
        let v = if b == b'%' {
            let hex = |c: u8| -> Option<u8> {
                match c {
                    b'0'..=b'9' => Some(c - b'0'),
                    b'a'..=b'f' => Some(c - b'a' + 10),
                    b'A'..=b'F' => Some(c - b'A' + 10),
                    _ => None,
                }
            };
            if i + 2 >= raw.len() {
                return None;
            }
            let v = (hex(raw[i + 1])? << 4) | hex(raw[i + 2])?;
            i += 3;
            v
        } else {
            i += 1;
            b
        };
        if v < 0x20 || v == 0x7f {
            return None;
        }
        out.push(v);
    }
    if out.first() != Some(&b'/') {
        return None;
    }
    String::from_utf8(out).ok()
}

enum ScanState {
    Ground,
    Esc,
    EscCharset,
    Csi,
    Osc,
    OscEsc,
}

const MAX_PARAMS: usize = 16;

// Hard per-block accumulation ceilings (the format-fuzz bounds). The budget
// machinery (`enforce_budget`) evicts only FROZEN blocks; the OPEN block, an
// in-progress table, and the nesting stacks all accumulate BETWEEN
// producer-chosen boundaries (newline / zone close / table close), and a
// hostile producer simply never emits one. Each of those therefore needs an
// incremental ceiling that is checked as bytes/frames ARRIVE, not at a
// boundary. All are fail-safe: at the cap, content is soft-wrapped or
// dropped, never grown -- halcyond IS the console, and its own OOM is a
// silent exit 1 (a no_std program's end when memory runs out), i.e. the
// machine's face vanishing.
const MAX_LINE_CELLS: usize = 4096; // == the CUF/CHA col clamps; a longer line soft-wraps
const MAX_OBJS_PER_BLOCK: usize = 4096; // also keeps the idx+1 encoding inside u16
const MAX_STYLES_PER_BLOCK: usize = 4096; // also bounds the style_idx scan (no O(n^2))
const MAX_SPAN_NEST: usize = 64; // em/obj nesting (wire caps 8/parse; this bounds the cross-feed leak)
const MAX_TABLE_ROWS: usize = 100_000;
const MAX_TABLE_COLS: usize = 256; // cells per row
const MAX_CELL_CHARS: usize = 4096;
// The pre/table in-progress accumulators (each uncharged to the block budget
// until close) are bounded by `transient_cap()` -- HALF the tile's scrollback
// share, floored -- NOT a fixed constant. A fixed 16 MiB, unscaled by tile
// count, let N tiles hold N x 16 MiB and OOM the 64 MiB heap (pre XOR table, so
// 16 MiB per tile). Since a tile's share is SESSION_SCROLLBACK_BUDGET/N, the
// per-tile half-share sums to SESSION_SCROLLBACK_BUDGET/2 regardless of N.

struct TableCap {
    cols: Vec<u8>,
    hdr: bool,
    rows: Vec<Vec<Vec<TCell>>>,
    row: Vec<Vec<TCell>>,
    cell: Vec<TCell>,
    /// How many cells of the row are done: the column of the next. A tile's rows
    /// are on its grid, and it keeps no more of them here than this.
    col: u8,
    in_row: bool,
    in_cell: bool,
    /// Running memory estimate (content + Vec overhead) of the capture; the
    /// incremental bound on a table the producer never closes.
    bytes: usize,
}

/// KT-1 cells mode: the spec of a table a tile's frames opened, kept for the
/// rows rebuilt from its tagged cells. A cell's serial lies in
/// [open_serial, close_serial]; the most recent spec whose open precedes the
/// cell is the cell's table.
struct TableSpec {
    open_serial: u32,
    close_serial: u32,
    cols: Vec<u8>,
    hdr: bool,
}

/// The bound on remembered table specs (a tile shows a handful of tables at
/// once; a spec older than this has scrolled out of every rebuild).
const MAX_TABLE_SPECS: usize = 32;

/// KT-1 cells mode: a `pre` or an `aside` a tile's frames opened. A cell's
/// serial lies in [open_serial, close_serial]; the open's serial is the
/// episode every line rebuilt from the block's cells carries.
struct BlockSpec {
    open_serial: u32,
    close_serial: u32,
    aside: bool,
}

/// The bound on remembered block specs, as for tables.
const MAX_BLOCK_SPECS: usize = 32;

/// The episode of every rebuilt `pre` or `aside` line whose block the registry
/// has let go. One value for all of them, so adjacent ones join as a pre's
/// rows did before the registry; their own serials differ row by row (an obj
/// or an em per row) and would split one block into a frame per row.
const UNKNOWN_EPISODE: u32 = u32::MAX;

/// What a rebuilt line's tags say about its structure (cells mode).
#[derive(Clone, Copy, Default)]
struct RowShape {
    pre: bool,
    aside: bool,
    /// Text in a table's cells and none outside them.
    cell: bool,
    hdr_row: bool,
    /// Written inside a prompt zone (TAG_PROMPT on the first tagged cell).
    prompt: bool,
    /// The serial of the rule frame this line follows, if any.
    rule: Option<u32>,
    /// The serial that names the line's `pre`, `aside` or table: the first one
    /// on it, and of a table's row the first in a cell, for blanks written before
    /// the table may stand to the left.
    serial: u32,
}

/// Trim a rebuilt line's tail of never-written cells (span 0, blank): the
/// grid's unused columns, not content. A typed or printed space carries its
/// frame's serial and stays.
fn trim_untagged_tail(cells: &mut Vec<vt::Cell>) {
    cells.truncate(without_untagged_tail(cells).len());
}

fn without_untagged_tail(cells: &[vt::Cell]) -> &[vt::Cell] {
    let blank = |c: &vt::Cell| c.span == 0 && (c.ch == ' ' || c.ch == '\0');
    &cells[..cells.iter().rposition(|c| !blank(c)).map_or(0, |i| i + 1)]
}

fn row_shape(cells: &[vt::Cell], spans: &SpanMap) -> RowShape {
    let mut shape = RowShape::default();
    let mut first = true;
    let mut beside = false;
    for c in cells {
        let tag = spans.get(c.span);
        beside |= c.ch != ' ' && c.ch != '\0' && tag.is_none_or(|t| t.em & TAG_CELL == 0);
        let Some(tag) = tag else {
            continue;
        };
        if first {
            first = false;
            shape.serial = c.span;
            shape.pre = tag.em & TAG_PRE != 0;
            shape.aside = tag.hdr & TAG_ASIDE != 0;
            shape.prompt = tag.em & TAG_PROMPT != 0;
            if tag.em & TAG_RULE != 0 {
                shape.rule = Some(c.span);
            }
        }
        if tag.em & TAG_CELL != 0 && !shape.cell {
            shape.cell = true;
            if !(shape.pre || shape.aside) {
                shape.serial = c.span;
            }
        }
        if tag.em & TAG_ROW_HDR != 0 {
            shape.hdr_row = true;
        }
    }
    shape.cell &= !beside;
    shape
}

/// Place one rebuilt logical line into `items` per its tags: a rule before
/// it (once per rule frame), a pre line joining the pre block of its episode
/// when that block is the last item, an aside line as a line of its episode,
/// a table row joining the table of the same spec (the blanks between cells
/// dropped; a cell's text is its TAG_CELL run per column, its start column
/// kept in `starts`), else a plain line. A line with text beside its cells is
/// a plain line too: a table has no place for it.
/// `interned` holds the line's cells with their styles already interned;
/// `raw` the same cells with their tags. Returns the item the line landed
/// in and its ROW within it (`usize::MAX` for a plain line; the pre line /
/// table row index otherwise) -- the address the hit-test inverts through,
/// since every row of one rebuilt table shares the item.
#[allow(clippy::too_many_arguments)]
fn place_tagged_line(
    items: &mut Vec<Item>,
    interned: Vec<TCell>,
    raw: &[vt::Cell],
    shape: RowShape,
    spec: Option<(u32, &[u8], bool)>,
    episode: u32,
    class: LineClass,
    spans: &SpanMap,
    last_rule: &mut u32,
) -> (usize, usize) {
    if let Some(s) = shape.rule {
        if s != *last_rule {
            *last_rule = s;
            items.push(Item::Rule);
        }
    }
    if shape.pre {
        if let Some(Item::Pre(lines)) = items.last_mut() {
            if lines.last().is_none_or(|l| l.episode == episode) {
                lines.push(Line::framed(interned, episode));
                let row = lines.len() - 1;
                return (items.len() - 1, row);
            }
        }
        items.push(Item::Pre(alloc::vec![Line::framed(interned, episode)]));
        return (items.len() - 1, 0);
    }
    if shape.aside {
        items.push(Item::Line(Line {
            cells: interned,
            class,
            episode,
        }));
        return (items.len() - 1, usize::MAX);
    }
    if shape.cell {
        let (src, cols) = match spec {
            Some((s, c, _)) => (s, c.to_vec()),
            None => (shape.serial, Vec::new()),
        };
        // Split into cells by column: consecutive TAG_CELL cells of one
        // column form the cell; anything else between them is padding.
        let mut row: Vec<Vec<TCell>> = Vec::new();
        let mut starts: Vec<usize> = Vec::new();
        // A column CHANGE starts the next cell (a run of one column is one
        // cell); past the column cap the text joins the last cell rather than
        // growing the row. The lists are no longer than what is in them. A cell
        // without text left only its place: the next one's column tells of it,
        // as far as a tag counts them.
        let mut end_cell = |col: usize, from: usize, to: usize| {
            while row.len() < col {
                row.push(Vec::new());
                starts.push(from);
            }
            if row.len() < MAX_TABLE_COLS {
                row.push(interned[from..to].to_vec());
                starts.push(from);
            } else if let Some(cell) = row.last_mut() {
                cell.extend_from_slice(&interned[from..to]);
            }
        };
        let n = raw.len().min(interned.len());
        let mut cell: Option<(usize, usize)> = None;
        for (i, c) in raw[..n].iter().enumerate() {
            let col = spans.get(c.span).filter(|t| t.em & TAG_CELL != 0).map(|t| tag_col(t.hdr));
            if cell.map(|c| c.0) != col {
                if let Some((col, from)) = cell {
                    end_cell(col, from, i);
                }
                cell = col.map(|col| (col, i));
            }
        }
        if let Some((col, from)) = cell {
            end_cell(col, from, n);
        }
        row.shrink_to_fit();
        starts.shrink_to_fit();
        // Empty trailing cells are real (a blank value column); a row with
        // NO cell content at all (a table's padding-only line) is dropped.
        if row.iter().all(|c| c.is_empty()) {
            return (items.len().saturating_sub(1), usize::MAX);
        }
        if let Some(Item::Table(t)) = items.last_mut() {
            if t.src == src && t.rows.len() < MAX_TABLE_ROWS {
                t.rows.push(row);
                t.starts.push(starts);
                let ri = t.rows.len() - 1;
                return (items.len() - 1, ri);
            }
        }
        // The header row is the one the tag names (TAG_ROW_HDR), never the
        // spec's flag alone: a table whose header row scrolled off earlier
        // restarts here with its first BODY row, which is not a header.
        items.push(Item::Table(TableModel {
            cols,
            hdr: shape.hdr_row,
            rows: alloc::vec![row],
            starts: alloc::vec![starts],
            src,
        }));
        return (items.len() - 1, 0);
    }
    items.push(Item::Line(Line {
        cells: interned,
        class,
        episode: 0,
    }));
    (items.len() - 1, usize::MAX)
}

/// An ended block, and the bytes that a still copy of the history holds of it alone,
/// because it has changed here since that was made.
pub struct Ended {
    block: Rc<Block>,
    theirs: usize,
}

/// The ended blocks of a history, the oldest first. A reader of the history
/// (`inspect`) may hold them too. An ended block still changes: rows leave the
/// screen after their zone has ended, an exit comes late, a later part of the zone
/// makes it a document. Whoever changes one that a reader holds changes a copy of its
/// own, of the lists too only to change those, and the reader keeps what it had.
#[derive(Default)]
pub struct Blocks {
    list: VecDeque<Ended>,
    /// The `theirs` of them all.
    theirs: usize,
}

type EachBlock<'a> = core::iter::Map<vec_deque::Iter<'a, Ended>, fn(&'a Ended) -> &'a Block>;

impl Blocks {
    pub fn len(&self) -> usize {
        self.list.len()
    }

    pub fn is_empty(&self) -> bool {
        self.list.is_empty()
    }

    pub fn iter(&self) -> EachBlock<'_> {
        fn block(b: &Ended) -> &Block {
            &b.block
        }
        self.list.iter().map(block)
    }

    pub fn get(&self, at: usize) -> Option<&Block> {
        self.list.get(at).map(|b| &*b.block)
    }

    pub fn front(&self) -> Option<&Block> {
        self.get(0)
    }

    pub fn back(&self) -> Option<&Block> {
        self.list.back().map(|b| &*b.block)
    }

    /// The same blocks, for a still copy.
    fn shared(&self) -> Blocks {
        let list = self.list.iter().map(|b| Ended { block: b.block.clone(), theirs: 0 }).collect();
        Blocks { list, theirs: 0 }
    }

    /// The block at `at`, to change it: its lists too if `lists` says so.
    fn own(&mut self, at: usize, lists: bool) -> Option<&mut Block> {
        let b = self.list.get_mut(at)?;
        let mut theirs = if Rc::strong_count(&b.block) > 1 { b.block.marks_bytes() } else { 0 };
        let block = Rc::make_mut(&mut b.block);
        if lists {
            theirs += block.own_lists();
        }
        b.theirs += theirs;
        self.theirs += theirs;
        Some(block)
    }

    /// The bytes that `own` copies to change the lists of the block at `at`.
    fn to_copy(&self, at: usize) -> usize {
        let b = &self.list[at].block;
        // One that is shared whole has its lists once.
        if Rc::strong_count(b) > 1 { b.marks_bytes() + b.lists_bytes(|_| true) } else { b.lists_bytes(|n| n > 1) }
    }

    fn push_back(&mut self, b: Block) {
        self.list.push_back(Ended { block: Rc::new(b), theirs: 0 });
    }

    fn pop_front(&mut self) -> Option<Rc<Block>> {
        let b = self.list.pop_front()?;
        self.theirs -= b.theirs;
        Some(b.block)
    }

    /// There is no still copy any more.
    fn settle(&mut self) {
        if core::mem::take(&mut self.theirs) > 0 {
            self.list.iter_mut().for_each(|b| b.theirs = 0);
        }
    }
}

impl core::ops::Index<usize> for Blocks {
    type Output = Block;
    fn index(&self, at: usize) -> &Block {
        &self.list[at].block
    }
}

impl<'a> IntoIterator for &'a Blocks {
    type Item = &'a Block;
    type IntoIter = EachBlock<'a>;
    fn into_iter(self) -> EachBlock<'a> {
        self.iter()
    }
}

/// The transcript: feed bytes in, read frozen blocks + the open tail out.
pub struct Transcript {
    frozen: Blocks,
    open: Block,
    /// The line being built (column-addressed; the line discipline).
    line: Vec<TCell>,
    col: usize,
    /// PL-3: raw cells of a soft-wrapped logical line being rejoined from
    /// ScrollOff rows -- held uninterned (self-contained style, so a block
    /// change mid-line interns cleanly at finalize) until a non-wrapped row
    /// ends the line. Bounded by MAX_LINE_CELLS (hard-split), the only window
    /// in which it is off-budget.
    scroll_pending: Vec<vt::Cell>,
    pal: Palette,
    pen: SgrPen,
    em_stack: Vec<u8>,
    obj_stack: Vec<u16>,
    // Suppressed-open counters (mirroring the wire layer): opens beyond
    // MAX_SPAN_NEST are counted, not pushed, so the matching close skips a
    // pop -- LIFO balance is preserved exactly while the stacks stay bounded.
    em_suppressed: u32,
    obj_suppressed: u32,
    hdr: u8,
    table: Option<TableCap>,
    /// KT-1 cells mode (`set_cells_mode`): frames only; structure is rebuilt
    /// from tagged cells. `cur_serial` is the frame being fed; `rule_pending`
    /// the rule EPISODE -- from a `rule` frame (its serial in `rule_serial`)
    /// until the tile reports cells written after it (`end_rule`), every tag
    /// noted meanwhile carries TAG_RULE, so the first line written after the
    /// rule places it wherever the rule's frames took the transcript (an
    /// inline open, a zone close, the next prompt); `last_rule_serial` dedupes
    /// the rebuilt rule across the two placement paths; `table_specs` the
    /// specs of the tables opened, keyed by open serial, for the rebuilt rows.
    cells_mode: bool,
    cur_serial: u32,
    /// Cells mode: the frame that began the open block, and whether text was
    /// written since. The block itself has rows only once they leave the screen.
    open_serial: u32,
    open_written: bool,
    rule_pending: bool,
    rule_serial: u32,
    last_rule_serial: u32,
    /// Cells mode: the zone of the last tagged row before the screen's first.
    /// An empty row has no tag, and one that begins the screen is of this zone.
    above: u64,
    /// Cells mode: the badges of forgotten zones that still have a row on the
    /// screen, in the zones' order.
    loose: VecDeque<(u64, i64)>,
    table_specs: VecDeque<TableSpec>,
    /// Cells mode: the specs of the `pre` and `aside` blocks opened, keyed by
    /// open serial, for the episodes of their rebuilt lines.
    block_specs: VecDeque<BlockSpec>,
    /// The open `aside`'s episode, 0 when none is open. An aside gathers
    /// nothing: its lines are the block's own, each carrying the episode.
    aside: u32,
    /// The open `pre`'s episode (byte-fed: its lines carry it).
    pre_episode: u32,
    /// The byte-fed episode count (a tile's episodes are frame serials).
    episodes: u32,
    /// PL-1b: the open `pre` block's lines, accumulated between open_op(Pre)
    /// and close_op(Pre). Built through the SAME line discipline (put_char /
    /// newline / flush_line) so tabs, spacing and `\r` behave verbatim; the
    /// flushed lines are redirected HERE instead of into the block's items.
    /// None = not in a pre. Bounded by the per-block line cap AND `pre_bytes`
    /// (`transient_cap()`, the tile's half-share); charged + cap-enforced at
    /// close (a bounded transient like `scroll_pending`).
    pre: Option<Vec<Line>>,
    /// PL-1b: bytes accumulated in the open `pre` (content only). The pre is
    /// uncharged to the block budget until close, so this bounds the transient
    /// independently -- an unclosed / hostile pre cannot exceed `transient_cap()`
    /// (the format-fuzz DoS floor, mirroring TableCap.bytes). Reset at open.
    pre_bytes: usize,
    // Escape-scanner state (persists across feeds via `carry`, but the
    // scanner itself also survives a split mid-sequence).
    state: ScanState,
    params: [u32; MAX_PARAMS],
    nparams: usize,
    cur_param: u32,
    csi_private: bool,
    // Partial trailing escape held back between feeds.
    carry: Vec<u8>,
    /// H-3d: the session's working directory -- ut's latest OSC 7 report
    /// (BEACON.md 12.11); empty until one arrives.
    cwd: String,
    /// The OSC body being scanned (bounded: an oversize body is dropped
    /// whole at its terminator, never truncated into a different value).
    osc_buf: Vec<u8>,
    osc_over: bool,
    // Partial UTF-8 held across feeds/events.
    utf8: [u8; 4],
    utf8_len: u8,
    utf8_need: u8,
    /// Latched on row-addressed / alt-screen control (13.4b's class
    /// boundary); the consumer clears it when it acts.
    pub raw_vt_intent: bool,
    next_id: u64,
    /// TC-1b (HALCYON 14.13): what a forget kept of the blocks the live
    /// screen still names, in id order. Found by id, never laid out or
    /// selected; charged to the budget and evicted before any frozen block
    /// (every one is older than all of them).
    husks: VecDeque<Husk>,
    /// The rows (`Item::flat_rows`) dropped from the FRONT so far, by every budget
    /// eviction and every forget. Monotonic: a reader's view lets go of the
    /// difference (`inspect::Inspection::settle`).
    rows_dropped: u64,
    blocks_dropped: u64,
    /// The bytes that a reader of the history holds beside it.
    held_beside: usize,
    /// The rows `push_scrolled_rows` has taken off a tile's grid so far
    /// (monotonic). Each moved every live-grid row up one, whatever the
    /// transcript made of it: a soft-wrapped half is held, a pre line joins
    /// its fence, so the transcript's rows are no count of them.
    rows_scrolled: u64,
    /// Rows a resize's reflow dropped off the grid that no ScrollOff has
    /// carried here yet: they left the grid at the resize, so
    /// `rows_scrolled()` counts them from then, and each row that arrives
    /// takes one back rather than leaving twice -- until the producer's
    /// repaint of the whole grid settles what never comes (`settle_grid_shed`).
    rows_shed: u64,
    /// The rows that had left a tile's grid as it last showed it. A row that scrolls here is still on the grid until
    /// the producer's repaint shows it gone (`note_grid_moved`); a resize's
    /// reflow takes its rows off at once.
    rows_left: u64,
    /// Odd while the rows arriving may be cut at a width the grid does not
    /// show: from a width change of a tile's grid, or a reply to a resize at
    /// another width, until the producer's repaint at the grid's dims. Rows
    /// cut at another width are no count of how far the grid's rows moved.
    rewraps: u64,
    /// One entry per logical line a scroll-off finalized, oldest first, the
    /// last `SCROLL_LINES_MAX`: where a view that is held by a row of the grid
    /// finds the line its text joined (`landed`).
    scroll_lines: VecDeque<ScrollLine>,
    /// Where the oldest remembered line's rows start, in `rows_scrolled`'s
    /// numbering.
    scroll_base: u64,
    /// Where the newest finalized line's rows end: every scrolled row past it
    /// is still held in `scroll_pending`.
    scroll_end: u64,
    stored_cost: usize,
    max_blocks: usize,
    /// Of the frozen blocks of a tile, those that go on with the zone of the
    /// one before. `max_blocks` counts zones: a long output is one command,
    /// however it is kept, and the byte budget bounds its parts.
    parts: usize,
    max_cost: usize,
    /// What the history may have itself while it stands still (`stand_still`), and no bound else.
    still_cost: usize,
    max_lines_per_block: usize,
    /// The OPEN block's byte cap: the budget evicts only FROZEN blocks, so
    /// an open block that never freezes escapes it entirely (the H-3b round
    /// F1: 10 000 soft-wrapped 4096-cell lines = 320 MiB before the line
    /// cap fires, against a 64 MiB heap). Crossing it freezes the block as
    /// a continuation, exactly as the line cap does, so eviction can reach
    /// the bytes. `max_cost / 8` by default.
    max_open_cost: usize,
    /// Bumps on every structural change (a consumer's cheap dirty check).
    pub seq: u64,
    /// The exit code of the most recently completed command, latched by
    /// its exit mark until the consumer takes it (`take_exit`): the tile
    /// status feed (H-3b-4). A latch, not a queue -- only the LAST exit is
    /// the tile's status.
    last_exit: Option<i64>,
    /// The same code, kept: the status bar's condition label reads it
    /// (`exit N`) without consuming the feed's latch.
    last_exit_code: Option<i64>,
    /// BEACON.md 12.12: the program's own name, latched from its
    /// `mark k=prog` until the tile takes it (`take_prog`) as its title.
    prog: Option<String>,
}

/// A program name longer than this is dropped whole (an OSC title's cap;
/// the strip's name is shown whole, so a hostile length is a hostile width).
const PROG_MAX: usize = 256;

/// Default caps: sized against the 13.3 budget (a content budget, not a
/// pixel budget; the layout cache is bounded separately).
pub const DEFAULT_MAX_BLOCKS: usize = 1000;
pub const DEFAULT_MAX_COST: usize = 32 << 20;
pub const DEFAULT_MAX_LINES_PER_BLOCK: usize = 10_000;
/// Where a tile cuts a long zone (`cut_tile_block`): several screens, and few
/// enough to be laid at each paint.
const TILE_LINES_PER_BLOCK: usize = 256;
/// The open block freezes at the smaller of `max_cost / 8` and this: every
/// line of a block that changed is laid at the next render, and of a block
/// straddling the view too, so the TIME a
/// frame takes is O(view + 2 x this), not O(share / 8) -- 4 MiB of cells at
/// a 32 MiB share. Its memory is the view's (`View`). It also bounds what a re-budget
/// cannot evict (the newest frozen block, sized by the cap in force when it
/// froze). 64 such blocks fill the default budget; the block cap holds 1000.
pub const OPEN_BLOCK_MAX_COST: usize = 512 << 10;

/// A history that stands still keeps at least this much: a terminal that has just
/// begun has something to scroll back to.
pub const STILL_MIN_COST: usize = 64 << 10;

/// What one retained line costs beyond its cells: the `Item` slot, the
/// `Line`'s vector header, and the allocator's per-block overhead. A cost
/// model that charged only cells let an empty line be free, and a count cap
/// alone is a budget the item count can spend past.
const ITEM_OVERHEAD: usize = core::mem::size_of::<Item>() + core::mem::size_of::<Line>() + 16;
/// What a husk costs beyond its objects: the block itself. Never zero, so the
/// byte budget bounds how many husks a tile keeps.
const HUSK_OVERHEAD: usize = core::mem::size_of::<Block>() + 3 * SHARED_LIST;
/// The least that a list or a text with bytes of its own takes of the heap.
const HEAP_BLOCK: usize = 32;
/// What one of a block's lists takes beyond what is in it: itself with its two counts.
const SHARED_LIST: usize = 48;
/// What a block takes without its lists and badges: itself with its two counts.
const MARKS: usize = core::mem::size_of::<Block>() + HEAP_BLOCK;
/// What a block of the history costs beyond what is in it: itself with its two
/// counts and its place in the list, its lists, the heap blocks of its items and its styles,
/// and the places that a list of styles is born with. A command that says one line
/// has a block or two of its own.
const BLOCK_OVERHEAD: usize =
    core::mem::size_of::<Block>() + 3 * SHARED_LIST + 3 * HEAP_BLOCK + 3 * core::mem::size_of::<Style>();
/// What an obj costs beyond its text: its slot in the block's table, and a
/// heap block with two counts for each of its texts. Never zero, so a stream
/// of bare `obj` frames cannot grow a table the budget does not see.
const OBJ_OVERHEAD: usize = core::mem::size_of::<Obj>() + 2 * HEAP_BLOCK;
/// What a cell of a table's row costs beyond its text: its list, a heap block
/// for that, and its start. A cell of one letter takes eight times the letter.
const CELL_OVERHEAD: usize = core::mem::size_of::<Vec<TCell>>() + HEAP_BLOCK + core::mem::size_of::<usize>();
/// What a table costs beyond its rows: the lists of its columns, its rows and
/// their starts.
const TABLE_OVERHEAD: usize = 3 * HEAP_BLOCK;

/// What a table's rows cost.
fn rows_cost(rows: &[Vec<Vec<TCell>>]) -> usize {
    let cell = |c: &Vec<TCell>| c.len() * core::mem::size_of::<TCell>() + CELL_OVERHEAD;
    rows.iter().map(|r| ITEM_OVERHEAD + r.iter().map(cell).sum::<usize>()).sum()
}
/// How many lines a scroll-off finalized the transcript remembers. A view held by a
/// row that left before those goes to the oldest of them (`landed`).
const SCROLL_LINES_MAX: usize = 1024;

/// More rows than any screen has.
const SCREEN_ROWS_MOST: u32 = 1024;

/// One logical line a scroll-off finalized: where its rows end in
/// `rows_scrolled`'s numbering, and where it is.
#[derive(Clone, Copy)]
struct ScrollLine {
    end: u64,
    at: LineAt,
}

/// One line of the history: its block, the item there, and the row in an item
/// of more (a table, a pre; `usize::MAX` for a plain line). It is that line's
/// for as long as the block is there and `forget` has not emptied it.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct LineAt {
    pub block: u64,
    pub item: usize,
    pub row: usize,
}

impl LineAt {
    /// A line that is gone: no block has this id.
    pub const GONE: LineAt = LineAt { block: u64::MAX, item: 0, row: 0 };
}

impl Transcript {
    pub fn new(pal: Palette) -> Transcript {
        Transcript::with_caps(
            pal,
            DEFAULT_MAX_BLOCKS,
            DEFAULT_MAX_COST,
            DEFAULT_MAX_LINES_PER_BLOCK,
        )
    }

    pub fn with_caps(
        pal: Palette,
        max_blocks: usize,
        max_cost: usize,
        max_lines: usize,
    ) -> Transcript {
        Transcript {
            frozen: Blocks::default(),
            open: Block::new(0, BlockKind::Foreign),
            last_exit: None,
            last_exit_code: None,
            prog: None,
            line: Vec::new(),
            col: 0,
            pen: SgrPen::new(&pal),
            pal,
            em_stack: Vec::new(),
            obj_stack: Vec::new(),
            em_suppressed: 0,
            obj_suppressed: 0,
            hdr: 0,
            table: None,
            cells_mode: false,
            cur_serial: 0,
            open_serial: 0,
            open_written: false,
            rule_pending: false,
            rule_serial: 0,
            last_rule_serial: 0,
            above: 0,
            loose: VecDeque::new(),
            table_specs: VecDeque::new(),
            block_specs: VecDeque::new(),
            aside: 0,
            pre_episode: 0,
            episodes: 0,
            pre: None,
            pre_bytes: 0,
            state: ScanState::Ground,
            cwd: String::new(),
            osc_buf: Vec::new(),
            osc_over: false,
            params: [0; MAX_PARAMS],
            nparams: 0,
            cur_param: 0,
            csi_private: false,
            carry: Vec::new(),
            scroll_pending: Vec::new(),
            utf8: [0; 4],
            utf8_len: 0,
            utf8_need: 0,
            raw_vt_intent: false,
            next_id: 1,
            husks: VecDeque::new(),
            rows_dropped: 0,
            blocks_dropped: 0,
            held_beside: 0,
            rows_scrolled: 0,
            rows_shed: 0,
            rows_left: 0,
            rewraps: 0,
            scroll_lines: VecDeque::new(),
            scroll_base: 0,
            scroll_end: 0,
            stored_cost: 0,
            max_blocks,
            parts: 0,
            max_cost,
            still_cost: usize::MAX,
            max_lines_per_block: max_lines.max(1),
            max_open_cost: open_cap(max_cost),
            seq: 0,
        }
    }

    /// HALCYON-INSTRUMENT 9.4 (I-7): re-theme the retained history in place
    /// on a live theme change. Every interned style in every block (frozen
    /// and open) and the live pen have their fg/bg remapped from `old`'s
    /// palette entries to `new`'s -- the SAME `vt::remap_color` the tile's
    /// pts host and the compositor's chrome use, so the scrollback agrees
    /// with the live screen the host re-emits beside it. A truecolor value
    /// equal to an old entry is remapped with it (the documented cost, 9.4);
    /// the cell TEXT is untouched. `pal` follows so a later append is in the
    /// new theme.
    pub fn remap_palette(&mut self, old: Palette, new: Palette) {
        if old == new {
            return;
        }
        for b in self.frozen.list.iter_mut() {
            Rc::make_mut(&mut b.block).remap_palette(old, new);
        }
        self.remap_the_rest(old, new);
    }

    /// `remap_palette` of all but the ended blocks.
    fn remap_the_rest(&mut self, old: Palette, new: Palette) {
        let map = |c: u32| vt::remap_color(old, new, c);
        self.open.remap_palette(old, new);
        // The half of a line that has left the screen has colours of its own.
        for c in self.scroll_pending.iter_mut() {
            c.fg = map(c.fg);
            c.bg = map(c.bg);
        }
        self.pen.fg = map(self.pen.fg);
        self.pen.bg = map(self.pen.bg);
        self.pal = new;
        self.seq = self.seq.wrapping_add(1);
    }

    /// The history as it is now, for a reader: nothing is ever fed to it. Its
    /// ended blocks are this one's too, until one of them changes; the open one
    /// is a copy.
    pub fn still(&self) -> Transcript {
        let mut t = Transcript::with_caps(self.pal, usize::MAX, usize::MAX, self.max_lines_per_block);
        t.cells_mode = self.cells_mode;
        t.frozen = self.frozen.shared();
        t.parts = self.parts;
        t.open = self.open.copy();
        (t.rows_dropped, t.blocks_dropped) = (self.rows_dropped, self.blocks_dropped);
        t.seq = self.seq;
        t
    }

    /// Let the oldest ended blocks go until `n` have gone (`blocks_dropped`).
    pub fn drop_to(&mut self, n: u64) {
        while self.blocks_dropped < n && self.drop_oldest() {}
    }

    /// The bytes that a still copy takes: its ended blocks are shared.
    pub fn still_bytes(&self) -> usize {
        self.open.footprint() + self.frozen.len() * core::mem::size_of::<Ended>()
    }

    /// The bytes that the history copies at most, while a still copy has its ended blocks,
    /// for all that changes no list of theirs: a zone of any length may become a document
    /// with one frame.
    pub fn marks_bytes(&self) -> usize {
        self.frozen.iter().map(Block::marks_bytes).sum()
    }

    /// What `live_block` of `grid` takes at most, with the half of a line that has left
    /// the screen: its cells twice, and for each change of colour or frame among them a
    /// style, an object and a cell of a table. A list that grows holds three times what
    /// is in it while it moves.
    pub fn live_bytes(&self, grid: &[vt::Cell]) -> usize {
        let cells = || self.scroll_pending.iter().chain(grid);
        let look = |c: &vt::Cell| (c.fg, c.bg, c.attrs, c.span);
        let runs = 1 + cells().zip(cells().skip(1)).filter(|(a, b)| look(a) != look(b)).count();
        let run = 3 * (core::mem::size_of::<Style>() + core::mem::size_of::<Obj>()) + CELL_OVERHEAD + 2 * HEAP_BLOCK;
        cells().count() * (core::mem::size_of::<vt::Cell>() + core::mem::size_of::<TCell>()) + runs * run
    }

    /// Of a still copy, the bytes of the ended blocks that it alone holds, counted from
    /// what it has: what the history it is of has to have reckoned (`Ended::theirs`).
    #[cfg(test)]
    pub(crate) fn left_alone_with(&self) -> usize {
        let of = |b: &Ended| match Rc::strong_count(&b.block) {
            1 => b.block.marks_bytes() + b.block.lists_bytes(|n| n == 1),
            _ => 0,
        };
        self.frozen.list.iter().map(of).sum()
    }

    /// The bytes that a still copy is alone with because of what has changed here.
    #[cfg(test)]
    pub(crate) fn theirs(&self) -> usize {
        self.frozen.theirs
    }

    /// `remap_palette` of this transcript and of a still copy of it, which has
    /// let go of as many blocks. What the two share changes once and stays shared.
    pub fn remap_palette_with(&mut self, still: &mut Transcript, old: Palette, new: Palette) {
        if old == new {
            return;
        }
        let nothing = Rc::new(Block::new(u64::MAX, BlockKind::Foreign));
        let mut theirs = still.frozen.list.iter_mut();
        for b in self.frozen.list.iter_mut() {
            let its = theirs.next();
            let same = its.as_ref().is_some_and(|its| Rc::ptr_eq(&its.block, &b.block));
            match its {
                Some(its) if same => {
                    its.block = nothing.clone();
                    Rc::make_mut(&mut b.block).remap_palette(old, new);
                    its.block = b.block.clone();
                }
                Some(its) => {
                    let (its, b) = (Rc::make_mut(&mut its.block), Rc::make_mut(&mut b.block));
                    if Rc::ptr_eq(&its.styles, &b.styles) {
                        its.styles = nothing.styles.clone();
                        b.remap_palette(old, new);
                        its.styles = b.styles.clone();
                    } else {
                        its.remap_palette(old, new);
                        b.remap_palette(old, new);
                    }
                }
                None => Rc::make_mut(&mut b.block).remap_palette(old, new),
            }
        }
        self.remap_the_rest(old, new);
        still.remap_the_rest(old, new);
    }

    pub fn palette(&self) -> Palette {
        self.pal
    }

    pub fn frozen_blocks(&self) -> &Blocks {
        &self.frozen
    }

    pub fn open_block(&self) -> &Block {
        &self.open
    }

    /// The un-frozen line under construction (the cursor's line).
    pub fn pending_line(&self) -> &[TCell] {
        &self.line
    }

    /// Take the latched exit of the most recently completed command, if
    /// one landed since the last take.
    pub fn take_exit(&mut self) -> Option<i64> {
        self.last_exit.take()
    }

    /// The exit code of the most recently completed command, if any has
    /// completed -- a peek, never consumed (the bar's `exit N` label).
    pub fn last_exit_code(&self) -> Option<i64> {
        self.last_exit_code
    }

    /// Take the program name the latest `mark k=prog` declared, if one
    /// landed since the last take (BEACON.md 12.12): the tile's title.
    pub fn take_prog(&mut self) -> Option<String> {
        self.prog.take()
    }

    /// H-3d: the session's working directory as last reported by the shell
    /// (OSC 7); empty before the first report.
    pub fn cwd(&self) -> &str {
        &self.cwd
    }

    /// HALCYON-INSTRUMENT 14.3: a command is running now -- the open block
    /// carries a cmd mark and no exit yet (the prompt has not returned).
    pub fn running(&self) -> bool {
        self.open.cmd.is_some() && self.open.exit.is_none()
    }

    /// H-3d: the command running now (the open output block's mark) or,
    /// between commands, the last one that ran.
    pub fn last_command(&self) -> Option<&str> {
        self.open
            .cmd
            .as_deref()
            .or_else(|| self.frozen.iter().rev().find_map(|b| b.cmd.as_deref()))
    }

    pub fn pending_col(&self) -> usize {
        self.col
    }

    /// Slice 1b test lever (HALCYON.md 14.7 staging, I-47): inject a decoded
    /// ARGB raster as its own frozen block, so the inline-image RENDER PATH --
    /// layout letterbox + `cartoon::Op::Image` blit -- can be witnessed on real
    /// hardware BEFORE the out-of-band channel (slice 3) or the decoder (slice
    /// 2) exist. Its producers are the console renderer's: the
    /// `thylacine.viewtest` bootarg gate and the inline-media place channel;
    /// there is no wire op for an image (that IS slice 3). `argb` is `w`-tight,
    /// `h` rows; a length mismatch or a zero dimension is ignored (fail-safe,
    /// like every other malformed reference on the render path). An image is a
    /// non-Line item, so the block's `class()` is Doc (the PROSE margins the
    /// Role::Image arm wants) with no styles table needed.
    /// Returns whether it placed one, in FRONT of the open block's rows.
    pub fn inject_image(&mut self, w: u32, h: u32, argb: Vec<u32>) -> bool {
        if w == 0 || h == 0 || argb.len() != (w as usize).saturating_mul(h as usize) {
            return false;
        }
        let id = self.next_id;
        self.next_id += 1;
        let cost = argb.len() * core::mem::size_of::<u32>() + ITEM_OVERHEAD + BLOCK_OVERHEAD;
        let mut b = Block::new(id, BlockKind::Foreign);
        b.items = Rc::new(alloc::vec![Item::Image { w, h, argb }]);
        b.cost = cost;
        self.stored_cost += cost;
        self.frozen.push_back(b);
        self.enforce_budget();
        self.seq = self.seq.wrapping_add(1);
        true
    }

    /// (em_stack, obj_stack) depths -- the nesting bound witness (F4).
    #[cfg(test)]
    pub(crate) fn nest_depths(&self) -> (usize, usize) {
        (self.em_stack.len(), self.obj_stack.len())
    }

    // --- the stream entry ---------------------------------------------------

    pub fn feed(&mut self, input: &[u8]) {
        self.seq = self.seq.wrapping_add(1);
        // Join the held-back tail with the new bytes (allocation-free when
        // nothing was held).
        let buf: Vec<u8>;
        let joined: &[u8] = if self.carry.is_empty() {
            input
        } else {
            let mut b = core::mem::take(&mut self.carry);
            b.extend_from_slice(input);
            buf = b;
            &buf
        };
        let cut = safe_cut(joined);
        let (head, tail) = joined.split_at(cut);
        if !tail.is_empty() {
            let mut c = Vec::with_capacity(tail.len());
            c.extend_from_slice(tail);
            self.carry = c;
        }
        for ev in wire::parse(head) {
            match ev {
                Event::Text(bytes) => self.scan_text(&bytes),
                Event::Open(op, args) => self.open_op(op, &args),
                Event::Close(op) => self.close_op(op),
                Event::Point(op, args) => self.point_op(op, &args),
            }
        }
    }

    // --- beacon events ------------------------------------------------------

    fn arg<'a>(args: &'a [wire::Arg], key: &str) -> Option<&'a str> {
        args.iter().find(|a| a.key == key).map(|a| a.value.as_str())
    }

    fn open_op(&mut self, op: Op, args: &[wire::Arg]) {
        // A `pre` or an `aside` nests no block op -- only inline `em`/`obj`
        // (BEACON.md 12.1 rule 5). While one is open, ignore any other open
        // (malformed nesting, incl. a nested `pre` or `aside`); em/obj still
        // color its cells via style_idx. The format-fuzz containment guard.
        if self.held() && !matches!(op, Op::Em | Op::Obj) {
            return;
        }
        match op {
            Op::Zone => {
                let kind = match Self::arg(args, "k") {
                    Some("prompt") => BlockKind::Prompt,
                    Some("output") => BlockKind::Output,
                    // `command` is RESERVED in v1; unknown k tolerated.
                    _ => BlockKind::Foreign,
                };
                self.freeze_open(kind, false);
            }
            Op::Table => {
                self.flush_line();
                let mut cols = Vec::new();
                if let Some(spec) = Self::arg(args, "cols") {
                    for b in spec.bytes().take(16) {
                        cols.push(match b {
                            b'r' => b'r',
                            b'c' => b'c',
                            _ => b'l',
                        });
                    }
                }
                let hdr = Self::arg(args, "hdr") == Some("1");
                if self.cells_mode {
                    // The spec a tile's rebuilt rows will need, keyed by this
                    // frame's serial (a cell's serial >= the open's); bounded.
                    if self.table_specs.len() >= MAX_TABLE_SPECS {
                        self.table_specs.pop_front();
                    }
                    self.table_specs.push_back(TableSpec {
                        open_serial: self.cur_serial,
                        close_serial: u32::MAX,
                        cols: cols.clone(),
                        hdr,
                    });
                    self.annotate_open();
                }
                self.table = Some(TableCap {
                    cols,
                    hdr,
                    rows: Vec::new(),
                    row: Vec::new(),
                    cell: Vec::new(),
                    col: 0,
                    in_row: false,
                    in_cell: false,
                    bytes: 0,
                });
            }
            Op::Row => {
                if let Some(t) = self.table.as_mut() {
                    if !t.in_row {
                        t.in_row = true;
                        t.row = Vec::new();
                        t.col = 0;
                    }
                }
            }
            Op::Cell => {
                if let Some(t) = self.table.as_mut() {
                    if t.in_row && !t.in_cell {
                        t.in_cell = true;
                        t.cell = Vec::new();
                    }
                }
            }
            Op::Em => {
                let class = match Self::arg(args, "class") {
                    Some("emph") => EM_EMPH,
                    Some("strong") => EM_STRONG,
                    Some("dim") => EM_DIM,
                    Some("code") => EM_CODE,
                    _ => EM_NONE,
                };
                self.em_push(class);
            }
            Op::Obj => {
                // The open block's cap binds objects too: a stream of objs
                // alone must still freeze the block, where the budget can
                // reach it. Checked before the push, so this obj lands whole
                // in whichever block is open -- but only where a freeze
                // splits nothing: a tile (its text is on the grid), or a
                // byte-fed zone between lines and outside a table or pre.
                // Anywhere else the line, the table or the pre would be cut
                // in two, so the obj waits for the next line to freeze it.
                let free = self.cells_mode
                    || (self.line.is_empty() && self.table.is_none() && !self.held());
                if free {
                    self.enforce_block_cap();
                }
                // At the count cap, or past the byte cap where no freeze was
                // free, degrade to the no-obj sentinel (0): the text stays,
                // unlinked; the block's obj table stops growing, the idx+1
                // encoding stays in u16, and the open/close still balance via
                // obj_push/pop.
                let idx = if self.open.objs.len() >= MAX_OBJS_PER_BLOCK
                    || self.open.cost >= self.max_open_cost
                {
                    0
                } else {
                    let ty = Self::arg(args, "type").unwrap_or("");
                    let refv = Self::arg(args, "ref").unwrap_or("");
                    let bytes = OBJ_OVERHEAD + ty.len() + refv.len();
                    self.open.cost += bytes;
                    // Symmetric with cells/tables/styles: charge stored_cost
                    // too, so eviction's `sub(dead.cost)` cannot drift the
                    // budget to zero (else max_cost never enforces).
                    self.stored_cost += bytes;
                    Rc::make_mut(&mut self.open.objs).push(Obj { ty: ty.into(), refv: refv.into() });
                    self.open.objs.len() as u16 // idx+1 encoding, <= u16::MAX
                };
                self.obj_push(idx);
            }
            Op::Hdr => {
                let level = match Self::arg(args, "level") {
                    Some("2") => 2,
                    Some("3") => 3,
                    _ => 1,
                };
                // `class=title` names the heading's ROLE (a title page's
                // herald); any other value is a section heading. Packed with
                // the level (HDR_TITLE) so the span tag stays one byte.
                let title = if Self::arg(args, "class") == Some("title") {
                    HDR_TITLE
                } else {
                    0
                };
                self.hdr = level | title;
                self.annotate_open();
            }
            // `pre` opens a preformatted block: flush the pending flow line,
            // then redirect subsequent flushed lines into the pre accumulator
            // (close_op(Pre) finalizes it). Not inside a table or a heading,
            // which holds inline text only (BEACON.md 12.1) and whose close
            // the pre's guard would swallow; the top guard already blocks a
            // nested pre.
            Op::Pre => {
                if self.table.is_none() && self.hdr == 0 {
                    self.flush_line();
                    self.pre = Some(Vec::new());
                    self.pre_bytes = 0;
                    self.col = 0;
                    self.pre_episode = self.open_episode(false);
                    if self.cells_mode {
                        self.annotate_open();
                    }
                }
            }
            // `aside` opens a passage set apart (HALCYON-VISUAL 8.4): the
            // pending line flushes, and every line until the close is the
            // block's own, carrying the aside's episode, which layout frames.
            // Not inside a table or a heading, as for `pre`.
            Op::Aside => {
                if self.table.is_none() && self.hdr == 0 {
                    self.flush_line();
                    self.col = 0;
                    self.aside = self.open_episode(true);
                    self.annotate_open();
                }
            }
            Op::Mark | Op::Rule => {} // point ops; a paired open is malformed -- ignore
        }
    }

    /// A `pre` or an `aside` is open: neither nests a block op.
    fn held(&self) -> bool {
        self.pre.is_some() || self.aside != 0
    }

    /// The episode of a `pre` or `aside` opening: in a tile the frame's
    /// serial, kept with the block's spec for the lines rebuilt from its
    /// cells; byte-fed, the next count. Never 0.
    fn open_episode(&mut self, aside: bool) -> u32 {
        if self.cells_mode {
            if self.block_specs.len() >= MAX_BLOCK_SPECS {
                self.block_specs.pop_front();
            }
            let open_serial = self.cur_serial.max(1);
            self.block_specs.push_back(BlockSpec {
                open_serial,
                close_serial: u32::MAX,
                aside,
            });
            open_serial
        } else {
            self.episodes = self.episodes.wrapping_add(1).max(1);
            self.episodes
        }
    }

    /// Cells mode: the open `pre` or `aside` ends at this frame.
    fn close_spec(&mut self, aside: bool) {
        if let Some(spec) = self.block_specs.back_mut() {
            if spec.aside == aside && spec.close_serial == u32::MAX {
                spec.close_serial = self.cur_serial;
            }
        }
    }

    fn close_op(&mut self, op: Op) {
        // Mirror of open_op's containment guard: while a `pre` or an `aside`
        // is open, only an inline em/obj close -- or the block's own close --
        // is meaningful.
        if self.pre.is_some() && !matches!(op, Op::Em | Op::Obj | Op::Pre) {
            return;
        }
        if self.aside != 0 && !matches!(op, Op::Em | Op::Obj | Op::Aside) {
            return;
        }
        // The table byte cap for this tile (half its scrollback share); read
        // before any self.table borrow below so the arms can pass/compare it.
        let byte_cap = self.transient_cap();
        let tile = self.cells_mode;
        match op {
            Op::Zone => {
                self.freeze_open(BlockKind::Foreign, false);
            }
            Op::Table => {
                if let Some(mut t) = self.table.take() {
                    // Tolerate unclosed row/cell at table close (the final
                    // row/cell -- bounded, one each -- still honors the caps).
                    if t.in_cell {
                        Self::table_push_cell(&mut t, byte_cap, tile);
                    }
                    if t.in_row && t.rows.len() < MAX_TABLE_ROWS {
                        t.rows.push(core::mem::take(&mut t.row));
                    }
                    // A frame-fed tile captured no text (the rows are on its
                    // grid): drop the empty shell -- the rows are rebuilt from
                    // the tagged cells at scroll-off / live layout; only the
                    // spec registered at open (`table_specs`) survives.
                    if self.cells_mode {
                        if let Some(spec) = self.table_specs.back_mut() {
                            if spec.close_serial == u32::MAX {
                                spec.close_serial = self.cur_serial;
                            }
                        }
                        return;
                    }
                    let cost = TABLE_OVERHEAD + rows_cost(&t.rows);
                    self.open.cost += cost;
                    self.stored_cost += cost;
                    let starts = t.rows.iter().map(|r| plain_starts(r)).collect();
                    Rc::make_mut(&mut self.open.items).push(Item::Table(TableModel {
                        cols: t.cols,
                        hdr: t.hdr,
                        rows: t.rows,
                        starts,
                        src: 0,
                    }));
                    self.enforce_block_cap();
                }
            }
            Op::Row => {
                if let Some(t) = self.table.as_mut() {
                    if t.in_cell {
                        Self::table_push_cell(t, byte_cap, tile);
                        t.in_cell = false;
                    }
                    if t.in_row {
                        // At the row cap or byte budget, drop the row (never
                        // grow the Vec-of-Vecs unboundedly on an unclosed
                        // table); else charge its overhead + keep it.
                        if tile {
                            // The header row was the first of them.
                            t.hdr = false;
                        } else if t.rows.len() < MAX_TABLE_ROWS && t.bytes < byte_cap {
                            t.bytes = t.bytes.saturating_add(ITEM_OVERHEAD);
                            t.row.shrink_to_fit();
                            t.rows.push(core::mem::take(&mut t.row));
                        } else {
                            t.row.clear();
                        }
                        t.in_row = false;
                    }
                }
            }
            Op::Cell => {
                if let Some(t) = self.table.as_mut() {
                    if t.in_cell {
                        Self::table_push_cell(t, byte_cap, tile);
                        t.in_cell = false;
                    }
                }
            }
            Op::Em => {
                self.em_pop();
            }
            Op::Obj => {
                self.obj_pop();
            }
            Op::Hdr => {
                self.hdr = 0;
            }
            Op::Pre => {
                // Flush the last pre line (routes into the accumulator), then
                // finalize the block: charge its cost (like Table) and push
                // the Item::Pre. A well-formed `pre` always balances; a stray
                // close with no open falls through (self.pre is None).
                self.flush_line();
                if self.cells_mode {
                    // The tile's pre lines live on its grid (tagged TAG_PRE);
                    // the accumulator here only carried the tag state.
                    if self.pre.take().is_some() {
                        self.close_spec(false);
                    }
                    return;
                }
                if let Some(lines) = self.pre.take() {
                    let mut cost = 0usize;
                    for l in lines.iter() {
                        cost += l.cells.len() * core::mem::size_of::<TCell>() + ITEM_OVERHEAD;
                    }
                    self.open.cost += cost;
                    self.stored_cost += cost;
                    Rc::make_mut(&mut self.open.items).push(Item::Pre(lines));
                    self.enforce_block_cap();
                }
            }
            Op::Aside => {
                if self.aside != 0 {
                    self.flush_line();
                    self.aside = 0;
                    if self.cells_mode {
                        self.close_spec(true);
                    }
                }
            }
            Op::Mark | Op::Rule => {}
        }
    }

    // Nesting-stack push/pop with the suppressed-open discipline: an open
    // beyond MAX_SPAN_NEST is counted, not pushed; the matching close skips a
    // pop. LIFO balance is exact, memory is bounded, and well-formed input
    // (wire-capped at depth 8/parse) never reaches the ceiling.
    fn em_push(&mut self, class: u8) {
        // An annotation opening in this zone is the zone's own, whether or
        // not a row of it has scrolled off yet (cells mode holds the rows on
        // the grid until they leave).
        self.annotate_open();
        if self.em_stack.len() >= MAX_SPAN_NEST {
            self.em_suppressed = self.em_suppressed.saturating_add(1);
        } else {
            self.em_stack.push(class);
        }
    }

    fn em_pop(&mut self) {
        if self.em_suppressed > 0 {
            self.em_suppressed -= 1;
        } else {
            self.em_stack.pop();
        }
    }

    fn obj_push(&mut self, idx: u16) {
        self.annotate_open();
        if self.obj_stack.len() >= MAX_SPAN_NEST {
            self.obj_suppressed = self.obj_suppressed.saturating_add(1);
        } else {
            self.obj_stack.push(idx);
        }
    }

    fn obj_pop(&mut self) {
        if self.obj_suppressed > 0 {
            self.obj_suppressed -= 1;
        } else {
            self.obj_stack.pop();
        }
    }

    /// Finalize the current cell into the row under the col cap + byte budget;
    /// past either, the cell is dropped (never grow an unclosed table).
    fn table_push_cell(t: &mut TableCap, byte_cap: usize, tile: bool) {
        t.col = t.col.saturating_add(1);
        if tile {
            return;
        }
        if t.row.len() < MAX_TABLE_COLS && t.bytes < byte_cap {
            t.bytes = t.bytes.saturating_add(CELL_OVERHEAD);
            t.cell.shrink_to_fit();
            t.row.push(core::mem::take(&mut t.cell));
        } else {
            t.cell.clear();
        }
    }

    fn point_op(&mut self, op: Op, args: &[wire::Arg]) {
        // PL-1b: a `pre` block contains only inline em/obj + text; a stray
        // point op inside it is malformed (the containment guard, mirroring
        // open_op/close_op). A RULE is refused: it would interleave into the
        // block or freeze it mid-accumulation. A MARK is the SHELL's, not the
        // program's: a `cmd` or `exit` mark arriving inside an open pre means
        // the program died between its open and its close, so the mark ENDS
        // the pre (finalized as-is, the abandoned-capture posture) and then
        // lands -- else a crashed command never keyed the tile or the bar,
        // which showed the PREVIOUS command's state.
        if self.held() {
            let shells = op == Op::Mark && matches!(Self::arg(args, "k"), Some("exit") | Some("cmd"));
            if !shells {
                return;
            }
            self.close_op(if self.pre.is_some() { Op::Pre } else { Op::Aside });
        }
        match op {
            Op::Mark => {
                // H-3d: the output zone's command (its first child, ut's
                // `mark k=cmd`): recorded on the block it opens.
                if Self::arg(args, "k") == Some("cmd") {
                    if let Some(t) = Self::arg(args, "text") {
                        if self.open.kind == BlockKind::Output {
                            self.open.cost += t.len();
                            // Symmetric with the obj/cell/table/style sites:
                            // charge stored_cost too, or eviction's
                            // `sub(dead.cost)` drifts the byte budget to zero
                            // and max_cost never enforces again (F1).
                            self.stored_cost += t.len();
                            self.open.cmd = Some(t.into());
                        }
                    }
                }
                // BEACON.md 12.12: the program names itself; an empty or
                // oversize name is dropped whole (never a truncated name).
                if Self::arg(args, "k") == Some("prog") {
                    if let Some(t) = Self::arg(args, "text") {
                        let t = t.trim();
                        if !t.is_empty() && t.len() <= PROG_MAX {
                            self.prog = Some(String::from(t));
                        }
                    }
                }
                if Self::arg(args, "k") == Some("exit") {
                    let code = Self::arg(args, "code").and_then(|c| c.parse::<i64>().ok());
                    if code.is_some() {
                        self.last_exit = code;
                        self.last_exit_code = code;
                        if self.open.kind != BlockKind::Foreign || self.open.has_content() || self.open_written {
                            self.open.exit = code;
                        } else if let Some(n) = self.frozen.len().checked_sub(1) {
                            // Tolerate the pre-deviation-8 floating order:
                            // a mark right AFTER the output close lands on
                            // the block it completed, the last one that was
                            // open: not on an older one that is still there
                            // where that one left nothing.
                            let last = &self.frozen[n];
                            if last.kind == BlockKind::Output && last.exit.is_none() && last.id + 1 == self.open.id {
                                let last = self.block_at_mut(n);
                                last.exit = code;
                                last.rev = last.rev.wrapping_add(1);
                            }
                        }
                    }
                }
            }
            Op::Rule => {
                if self.cells_mode {
                    // Tagged onto the cells that follow (TAG_RULE) until the
                    // tile reports cells written after this frame; the tile
                    // places the rule before the first line carrying it.
                    self.rule_pending = true;
                    self.rule_serial = self.cur_serial;
                    self.annotate_open();
                    return;
                }
                self.flush_line();
                Rc::make_mut(&mut self.open.items).push(Item::Rule);
                self.enforce_block_cap();
            }
            _ => {}
        }
    }

    // --- block lifecycle ----------------------------------------------------

    /// Freeze the open block (if it earned it) and start the next one.
    /// Beacon spans die at the boundary; the SGR pen persists.
    fn freeze_open(&mut self, next: BlockKind, continuation: bool) {
        self.flush_line();
        // A tile's table and pre hold no text -- their rows are on its grid,
        // tagged -- only the state its frames tag cells under; a continuation
        // is the same zone going on, so they stay open across it.
        let keep_structure = self.cells_mode && continuation;
        // An abandoned table capture at a block boundary flushes as-is
        // (renderer hygiene: content beats loss).
        if self.table.is_some() && !keep_structure {
            self.close_op(Op::Table);
        }
        // Symmetric with the table arm: an open `pre` at a block boundary is
        // finalized into THIS block, where its cells' block-relative style
        // indices are valid. Without it the Item::Pre commits to the fresh block
        // below (0 styles) and layout_block's `b.styles[sid]` panics on a stale
        // index -- reachable from a byte stream interleaving a ScrollOff (or a
        // tile-split's set_max_cost) between pre-open and pre-close. Inline (no
        // re-entrant enforce_block_cap -- the mem::replace below freezes this
        // block); a pre spanning a block-freeze is split, its post-freeze
        // content resuming as ordinary lines. An empty accumulator (a tile's
        // always is) finalizes to nothing: an empty fence would be a history
        // row that no line added.
        // An open aside's lines are already the block's own, so it goes on
        // across a continuation; no zone frame reaches here while a `pre` or
        // an `aside` is open (open_op's guard).
        if !keep_structure {
            if let Some(lines) = self.pre.take() {
                if !lines.is_empty() {
                    let mut cost = 0usize;
                    for l in lines.iter() {
                        cost += l.cells.len() * core::mem::size_of::<TCell>() + ITEM_OVERHEAD;
                    }
                    self.open.cost += cost;
                    self.stored_cost += cost;
                    Rc::make_mut(&mut self.open.items).push(Item::Pre(lines));
                }
                self.pre_bytes = 0;
            }
        }
        // Cells mode: a zone-less block whose text is still on the grid has
        // no items, but its obj table is what the grid's tags index -- drop
        // it and the grid's objects resolve to nothing. Kept, it lays to 0 px.
        // Cells mode keeps an ANNOTATED zone-less block too (an `em` with
        // no zone around it): its rows are still on the grid naming it, and
        // the class they carry when they scroll off is this block's -- a
        // dropped id resolves to no block and the row would fall to the
        // raw default (the scale round's F7).
        let keep = self.open.has_content()
            || self.open.kind != BlockKind::Foreign
            || (self.cells_mode && (!self.open.objs.is_empty() || self.open.annotated_own));
        // Ids are monotonic and NEVER recycled, dropped block or not: in
        // cells mode the dropped block's cells are still on the grid with
        // tags naming its id, and a successor wearing the same id would
        // inherit their annotations (a zone-less `em` line's Doc class
        // leaking onto the raw output zone after it). A dropped id resolves
        // to no block, which every lookup already tolerates.
        let id = self.next_id;
        self.next_id += 1;
        let mut b = core::mem::replace(&mut self.open, Block::new(id, next));
        self.open.continuation = continuation;
        self.open.from_cells = self.cells_mode;
        if self.stands_still() {
            // Only the block that was open then could go on past it.
            self.max_open_cost = open_cap(self.max_cost());
        }
        if !continuation {
            self.open_serial = self.cur_serial;
            self.open_written = false;
            // A rule that waits for its line stands over the next one to come,
            // which is of the block that begins here.
            self.open.annotated_own = self.rule_pending;
        }
        // A continuation is the SAME zone going on: its frames were cleared
        // with the freeze, but the zone's own annotation still classes it
        // (the scale round's F7) -- else the remainder of a heading's zone
        // laid as a mono island where its first half laid as a document.
        if continuation {
            self.open.annotated_own = b.annotated_own;
            // ...and it has one exit, which stands under its last row: one
            // that came already (a program's own mark) goes on with it. Else
            // the same command still runs: without its mark here, `running()`
            // reads false and Super+Q closes the job unasked
            // (HALCYON-INSTRUMENT 14.5).
            self.open.exit = b.exit.take();
            if self.open.exit.is_none() {
                if let Some(cmd) = b.cmd.as_ref() {
                    self.open.cost += cmd.len();
                    self.stored_cost += cmd.len();
                    self.open.cmd = Some(cmd.clone());
                }
            }
        }
        if keep {
            Rc::make_mut(&mut b.items).shrink_to_fit();
            let cost = BLOCK_OVERHEAD + b.styles.len() * core::mem::size_of::<Style>();
            b.cost += cost;
            self.stored_cost += cost;
            self.parts += usize::from(b.continuation && self.cells_mode);
            self.frozen.push_back(b);
            self.enforce_budget();
        } else {
            // What it was charged (its objs, a carried command) leaves the
            // budget with it, or stored_cost drifts up past every block that
            // remains and the budget evicts history it has room for.
            self.stored_cost = self.stored_cost.saturating_sub(b.cost);
        }
        self.em_stack.clear();
        self.obj_stack.clear();
        self.em_suppressed = 0;
        self.obj_suppressed = 0;
        self.hdr = 0;
    }

    /// The bytes that count against the budget: what is stored, and what a still copy holds
    /// beside it once somebody reads that (`set_held_beside`). One of a press that nobody has
    /// seen costs no history, also when a late row makes it hold a block of its own.
    pub fn counted(&self) -> usize {
        let beside = if self.held_beside > 0 { self.held_beside.saturating_add(self.frozen.theirs) } else { 0 };
        self.stored_cost.saturating_add(beside)
    }

    fn over_budget(&self) -> bool {
        self.counted() > self.max_cost || self.stored_cost > self.still_cost
    }

    fn enforce_budget(&mut self) {
        while self.frozen.len() - self.parts > self.max_blocks
            || (self.over_budget() && (self.frozen.len() > 1 || !self.husks.is_empty()))
        {
            // Over on bytes, the husks go first: each is older than every
            // frozen block, and none holds anything a view shows.
            if self.over_budget() {
                if let Some(h) = self.husks.pop_front() {
                    self.stored_cost = self.stored_cost.saturating_sub(h.block.cost);
                    continue;
                }
            }
            if !self.drop_oldest() {
                break;
            }
        }
    }

    fn drop_oldest(&mut self) -> bool {
        let Some(dead) = self.frozen.pop_front() else {
            return false;
        };
        self.stored_cost = self.stored_cost.saturating_sub(dead.cost);
        self.parts -= usize::from(dead.continuation && self.cells_mode);
        self.rows_dropped += dead.flat_rows() as u64;
        self.blocks_dropped += 1;
        true
    }

    /// TC-1b (HALCYON 14.13): forget the history -- every frozen block, the
    /// open block's items, the half-rejoined scrolled-off line, and the lines
    /// a byte-fed zone's open pre has gathered and the rows its open table
    /// has finished -- and nothing else. The open block keeps its identity,
    /// its tables and its zone's class, so a running command's later rows and
    /// its zone close still land in it; the in-flight structure stays open,
    /// with the row still being written; of its objects, those the span
    /// ring, an open span or that row still uses. A block `named` names --
    /// the `(block, obj)` pairs the tile's span ring holds (every cell on
    /// the grid, in flight or on a hidden main screen resolves through one),
    /// obj 0 for the block's
    /// class alone -- survives as a husk.
    pub fn forget(&mut self, named: &BTreeSet<(u64, u16)>) {
        let mut rows = self.open.flat_rows();
        for h in core::mem::take(&mut self.husks) {
            if named
                .range((h.block.id, 0)..=(h.block.id, u16::MAX))
                .next()
                .is_some()
            {
                self.husks.push_back(h.keep_named(named));
            }
        }
        self.parts = 0;
        self.blocks_dropped += self.frozen.len() as u64;
        for b in core::mem::take(&mut self.frozen).iter() {
            rows += b.flat_rows();
            self.loose.extend(b.failed().filter(|_| self.cells_mode).map(|code| (b.id, code)));
            if named.range((b.id, 0)..=(b.id, u16::MAX)).next().is_some() {
                self.husks.push_back(Husk::of(b, named));
            }
        }
        // In id order, whatever order the blocks froze in (an injected image
        // freezes ahead of the block open when it came).
        self.husks.make_contiguous().sort_by_key(|h| h.block.id);
        // A zone's class is decided per zone: latch it before its items go.
        self.open.annotated_own = self.open.annotated();
        self.open.items = Rc::default();
        self.open.badges.clear();
        self.open.rev = self.open.rev.wrapping_add(1);
        // The held half ends here: no later row joins a line it began.
        if !self.scroll_pending.is_empty() {
            self.scroll_pending.clear();
            self.note_scroll_line(LineAt::GONE);
        }
        // A byte-fed zone gathers an open pre's lines and an open table's
        // finished rows itself: they are history. The row still being written
        // stays, as the pending line does -- and with it the column a tile's
        // next cell is tagged with (a tile's accumulators hold no text).
        if let Some(p) = self.pre.as_mut() {
            p.clear();
        }
        self.pre_bytes = 0;
        if let Some(t) = self.table.as_mut() {
            if !t.rows.is_empty() {
                t.rows.clear();
                // The header row was the first of them.
                t.hdr = false;
            }
            t.bytes = t.cell.len() * core::mem::size_of::<TCell>()
                + t.row
                    .iter()
                    .map(|c| CELL_OVERHEAD + c.len() * core::mem::size_of::<TCell>())
                    .sum::<usize>();
        }
        // The open block's objects only forgotten rows used go with them (a
        // copy a scrolled row brought in, an own object whose cells are
        // gone): blanked, not removed, so the indices the rest use still
        // hold. Kept: what the span ring names, an open obj span, and what
        // the pending line or the table row still being written uses.
        let mut used: BTreeSet<u16> = named
            .range((self.open.id, 1)..=(self.open.id, u16::MAX))
            .map(|&(_, o)| o)
            .collect();
        used.extend(self.obj_stack.iter().copied().filter(|&o| o != 0));
        let styles = &self.open.styles;
        let writing = self
            .table
            .iter()
            .flat_map(|t| t.cell.iter().chain(t.row.iter().flatten()));
        used.extend(
            self.line
                .iter()
                .chain(writing)
                .map(|c| styles.get(c.style as usize).map_or(0, |st| st.obj))
                .filter(|&o| o != 0),
        );
        for (i, o) in Rc::make_mut(&mut self.open.objs).iter_mut().enumerate() {
            if !used.contains(&(i as u16 + 1)) {
                *o = Obj::default();
            }
        }
        self.open.cost = retained_cost(&self.open);
        // The bar's `exit N` names a command the history held.
        self.last_exit_code = None;
        self.stored_cost = self.open.cost + self.husks.iter().map(|h| h.block.cost).sum::<usize>();
        self.rows_dropped += rows as u64;
        // A husk can cost more than the block it was.
        self.enforce_budget();
        if self.stands_still() {
            self.stand_here();
        }
        self.seq = self.seq.wrapping_add(1);
    }

    /// The rows (`Item::flat_rows`) dropped from the front so far (monotonic).
    pub fn rows_dropped(&self) -> u64 {
        self.rows_dropped
    }

    /// The ended blocks that went with those rows.
    pub fn blocks_dropped(&self) -> u64 {
        self.blocks_dropped
    }

    /// Count `bytes` that a reader holds beside the history against its budget from
    /// now on. What of the ended blocks its still copy comes to hold alone is counted as
    /// that happens, and goes with the block here.
    pub fn set_held_beside(&mut self, bytes: usize) {
        if bytes != self.held_beside {
            self.held_beside = bytes;
            self.enforce_budget();
        }
    }

    /// There is no still copy any more: nothing is held beside the history.
    pub fn nobody_reads(&mut self) {
        self.held_beside = 0;
        self.frozen.settle();
    }

    /// The rows that have left a tile's grid so far: scrolled into this
    /// transcript, or dropped by a resize and still on their way. It goes
    /// down only when a resize's repaint settles rows the producer kept.
    pub fn rows_scrolled(&self) -> u64 {
        self.rows_scrolled.saturating_add(self.rows_shed)
    }

    /// The rows that had left a tile's grid as the producer last painted it: the
    /// number of the grid's first row. It moves when the grid does: at a
    /// resize's reflow, and at each repaint of the producer's.
    pub fn rows_left(&self) -> u64 {
        self.rows_left
    }

    /// How many rows at the top of a tile's grid are here already: they left
    /// the producer's screen, and the repaint that shows it is on its way. The
    /// screen begins behind them, or it would show them a second time. None
    /// while a re-cut is unsettled: rows arrive cut at another width than the
    /// grid's then, and their count is none of its rows.
    pub fn rows_here(&self) -> usize {
        if self.rewraps % 2 == 1 {
            return 0;
        }
        usize::try_from(self.rows_scrolled().saturating_sub(self.rows_left)).unwrap_or(usize::MAX)
    }

    /// The number of the screen's first row, the first of the grid that is not
    /// here: what a view that is held by a row of the grid goes by. It moves as rows
    /// arrive, and the repaint that shows them gone changes nothing.
    pub fn first_row(&self) -> u64 {
        self.rows_left.saturating_add(self.rows_here() as u64)
    }

    /// Whether the fragment of a line that is held here, if any, goes on in the
    /// screen's first row, whatever the producer said of the row that was the
    /// first before: every row up to it has arrived.
    pub fn reaches_screen(&self) -> bool {
        self.rewraps % 2 == 0 && self.rows_shed == 0
    }

    /// Whether half a line is held: the last row that arrived was wrapped.
    pub fn holds_fragment(&self) -> bool {
        !self.scroll_pending.is_empty()
    }

    /// A resize's reflow dropped `n` rows off the top of the grid
    /// (`Grid::resize`). The grid's top rows that scrolled here before the
    /// repaint that shows them gone are here already; the producer's
    /// ScrollOff delivers the rest later.
    pub fn note_grid_shed(&mut self, n: usize) {
        if n > 0 {
            let here = self.rows_scrolled().saturating_sub(self.rows_left);
            self.rows_shed = self.rows_shed.saturating_add((n as u64).saturating_sub(here));
            self.rows_left = self.rows_left.saturating_add(n as u64);
            self.seq = self.seq.wrapping_add(1);
        }
    }

    /// The screen was erased: what is written on it from here on is the open
    /// zone's or a later one's.
    pub fn note_screen_erased(&mut self) {
        // A badge copies no list: nothing is asked for.
        self.settle_badges(self.open.id, self.place_for(None, false, |_| true));
        self.above = self.open.id;
    }

    /// After a forget: a badge stays while its command has a row on the screen,
    /// whose first line is of zone `first`; None: of a zone behind every one
    /// that has lost a row.
    pub fn forget_badges(&mut self, first: Option<u64>) {
        let first = first.unwrap_or(self.above + 1);
        self.loose.retain(|&(id, _)| id >= first);
    }

    /// The rows of every zone before `zone` have left the screen: the badges of
    /// the forgotten ones stand in the block at `at`, behind its last row.
    fn settle_badges(&mut self, zone: u64, at: usize) {
        while let Some((_, code)) = self.loose.pop_front_if(|b| b.0 < zone) {
            let b = self.block_at_mut(at);
            b.badges.push((b.items.len(), code));
            b.rev = b.rev.wrapping_add(1);
        }
    }

    /// The producer's repaint is on the grid: the rows that left its grid
    /// before it are gone from what the grid shows (one cut before a resize
    /// can show rows the reflow dropped; they stay counted). While a re-cut
    /// is unsettled every repaint is a change, count or none: it paints over
    /// rows the re-cut holds in place.
    pub fn note_grid_moved(&mut self) {
        let left = self.rows_scrolled();
        if left != self.rows_left || self.rewraps % 2 == 1 {
            self.rows_left = left;
            self.seq = self.seq.wrapping_add(1);
        }
    }

    /// The producer has repainted the whole grid at its present dims, which
    /// it does after applying a resize and its ScrollOff: a dropped row
    /// nothing carried here is on the grid again, and the grid is the
    /// producer's cut again. The producer sheds fewer than the mirror when
    /// it applies only the last of several resizes, or when the mirror was
    /// behind it.
    pub fn settle_grid_shed(&mut self) {
        if self.rows_shed > 0 {
            self.rows_shed = 0;
            self.seq = self.seq.wrapping_add(1);
        }
        if self.rewraps % 2 == 1 {
            self.rewraps += 1;
            self.seq = self.seq.wrapping_add(1);
        }
    }

    /// The grid's width changed, or a reply to a resize arrived at another
    /// width: the producer re-cuts its main screen at every width it
    /// applies, beneath the alt screen too, so until its repaint at the
    /// grid's dims settles it, rows arrive cut at widths the grid does not
    /// show.
    pub fn note_grid_recut(&mut self) {
        if self.rewraps % 2 == 0 {
            self.rewraps += 1;
            self.seq = self.seq.wrapping_add(1);
        }
    }

    /// Odd while a re-cut is unsettled (`rewraps`).
    pub fn rewraps(&self) -> u64 {
        self.rewraps
    }

    fn at_its_caps(&self, b: &Block) -> bool {
        b.items.len() >= self.max_lines_per_block || b.cost >= self.max_open_cost
    }

    /// The per-block caps: an endless un-zoned stream must not grow one
    /// block unboundedly, by LINE COUNT or by BYTES -- freeze and continue,
    /// same kind, marked. The byte cap is the one that binds first under
    /// the soft-wrap (each wrapped line is MAX_LINE_CELLS cells).
    fn enforce_block_cap(&mut self) {
        if self.at_its_caps(&self.open) {
            let kind = self.open.kind;
            self.freeze_open(kind, true);
        }
    }

    fn flush_line(&mut self) {
        if self.line.is_empty() {
            return;
        }
        let cells = core::mem::take(&mut self.line);
        self.col = 0;
        // PL-1b: inside a `pre`, the flushed line joins the pre accumulator
        // instead of the block items -- bounded by the per-block line cap (each
        // line is already <= MAX_LINE_CELLS via put_char's soft-wrap). Charged
        // + cap-enforced at close_op(Pre).
        let cap = self.max_lines_per_block;
        let byte_cap = self.transient_cap();
        if let Some(pre) = self.pre.as_mut() {
            // Bounded by BOTH the line cap and the byte budget (the pre is
            // uncharged to the block until close; transient_cap() -- the tile's
            // half-share -- bounds the transient). A line past either is dropped.
            if pre.len() < cap && self.pre_bytes < byte_cap {
                self.pre_bytes += cells.len() * core::mem::size_of::<TCell>();
                pre.push(Line::framed(cells, self.pre_episode));
            }
            return;
        }
        let cost = cells.len() * core::mem::size_of::<TCell>() + ITEM_OVERHEAD;
        self.open.cost += cost;
        self.stored_cost += cost;
        Rc::make_mut(&mut self.open.items).push(Item::Line(Line::framed(cells, self.aside)));
        self.enforce_block_cap();
    }

    // --- the VT-subset text scanner -----------------------------------------

    fn scan_text(&mut self, bytes: &[u8]) {
        for &b in bytes {
            self.scan_byte(b);
        }
    }

    fn scan_byte(&mut self, b: u8) {
        match self.state {
            ScanState::Ground => match b {
                0x1b => {
                    self.utf8_len = 0;
                    self.utf8_need = 0;
                    self.state = ScanState::Esc;
                }
                b'\n' => {
                    self.newline();
                }
                b'\r' => {
                    self.col = 0;
                }
                b'\t' => {
                    let next = (self.col / 8 + 1) * 8;
                    while self.col < next {
                        self.put_char(' ');
                    }
                }
                0x08 => {
                    if self.col > 0 {
                        self.col -= 1;
                    }
                }
                0x00..=0x1f | 0x7f => {} // other C0 + DEL: dropped
                _ => self.utf8_byte(b),
            },
            ScanState::Esc => match b {
                b'[' => {
                    self.nparams = 0;
                    self.cur_param = 0;
                    self.csi_private = false;
                    self.state = ScanState::Csi;
                }
                b']' => {
                    self.osc_buf.clear();
                    self.osc_over = false;
                    self.state = ScanState::Osc;
                }
                b'(' | b')' => self.state = ScanState::EscCharset,
                b'D' | b'M' | b'E' | b'7' | b'8' | b'c' => {
                    // Index/reverse-index/save-restore/reset: cursor-motion
                    // era control -- fullscreen intent in a flowed block.
                    self.raw_vt_intent = true;
                    self.state = ScanState::Ground;
                }
                _ => self.state = ScanState::Ground,
            },
            ScanState::EscCharset => self.state = ScanState::Ground,
            ScanState::Csi => match b {
                b'0'..=b'9' => {
                    self.cur_param = self
                        .cur_param
                        .saturating_mul(10)
                        .saturating_add((b - b'0') as u32);
                }
                b';' | b':' => self.push_param(),
                b'?' => self.csi_private = true,
                0x20..=0x2f => {} // intermediates: swallowed
                0x40..=0x7e => {
                    self.push_param();
                    self.dispatch_csi(b);
                    self.state = ScanState::Ground;
                }
                _ => self.state = ScanState::Ground, // malformed: abandon
            },
            ScanState::Osc => match b {
                0x07 => {
                    self.osc_end();
                    self.state = ScanState::Ground;
                }
                0x1b => self.state = ScanState::OscEsc,
                _ => self.osc_push(b), // the body, bounded; OSC 7 is read at the end
            },
            ScanState::OscEsc => {
                if b == b'\\' {
                    self.osc_end();
                    self.state = ScanState::Ground;
                } else {
                    self.osc_push(0x1b);
                    self.osc_push(b);
                    self.state = ScanState::Osc;
                }
            }
        }
    }

    fn osc_push(&mut self, b: u8) {
        if self.osc_over {
            return;
        }
        if self.osc_buf.len() >= OSC_MAX {
            self.osc_over = true;
            self.osc_buf.clear();
            return;
        }
        self.osc_buf.push(b);
    }

    /// The OSC terminated: the one foreign OSC this sink interprets is 7,
    /// the working-directory report (`7;file://<host><path>`, BEACON.md
    /// 12.11). Ours only when the host is empty or `localhost`; the path is
    /// percent-decoded, must be absolute, and may carry no control byte.
    /// Everything else -- another OSC, an oversize body -- is dropped.
    fn osc_end(&mut self) {
        let over = self.osc_over;
        self.osc_over = false;
        if over {
            self.osc_buf.clear();
            return;
        }
        if let Some(rest) = self.osc_buf.strip_prefix(b"7;") {
            let body = rest.to_vec();
            self.apply_cwd_report(&body);
        }
        self.osc_buf.clear();
    }

    /// H-3d (BEACON.md 12.11): the working-directory report's body (after
    /// `7;`) -- from this scanner's own OSC arm on the console path, or
    /// forwarded raw by a tile's kaua-term (`Control::Osc7Raw`). One decoder
    /// for both: ours only when the host is empty or `localhost`; the path
    /// percent-decoded, absolute, control-free -- else the report is dropped
    /// whole and the directory stands. Bounded by the caller (the 256-byte
    /// OSC body cap at both producers).
    pub fn apply_cwd_report(&mut self, body: &[u8]) {
        if body.len() > OSC_MAX {
            return;
        }
        if let Some(url) = body.strip_prefix(b"file://") {
            let slash = url.iter().position(|&b| b == b'/').unwrap_or(url.len());
            let (host, path) = url.split_at(slash);
            if (host.is_empty() || host == b"localhost") && !path.is_empty() {
                if let Some(p) = pct_decode_path(path) {
                    self.cwd = p;
                }
            }
        }
    }

    fn push_param(&mut self) {
        if self.nparams < MAX_PARAMS {
            self.params[self.nparams] = self.cur_param;
            self.nparams += 1;
        }
        self.cur_param = 0;
    }

    fn dispatch_csi(&mut self, fin: u8) {
        let p1 = if self.nparams > 0 { self.params[0] } else { 0 };
        match fin {
            b'm' => {
                // The trailing implicit param: `CSI m` pushed one 0; a bare
                // reset either way. Pass exactly what the grid would.
                let n = self.nparams;
                let mut pen = self.pen;
                pen.apply(&self.pal, &self.params[..n]);
                self.pen = pen;
            }
            b'K' => match p1 {
                0 => self.line.truncate(self.col.min(self.line.len())),
                1 => {
                    let end = self.col.min(self.line.len().saturating_sub(1));
                    let style = self.style_idx();
                    for i in 0..=end {
                        if i < self.line.len() {
                            self.line[i] = TCell { ch: ' ', style, rest: false };
                        }
                    }
                }
                2 => self.line.clear(),
                _ => {}
            },
            b'C' => {
                self.col = self.col.saturating_add(p1.max(1) as usize).min(4096);
            }
            b'D' => {
                self.col = self.col.saturating_sub(p1.max(1) as usize);
            }
            b'G' => {
                self.col = (p1.max(1) as usize - 1).min(4096);
            }
            b'h' | b'l' => {
                // Only the alt-screen family latches intent; other modes
                // (DECAWM, cursor visibility) are grid concerns, ignored.
                if self.csi_private && matches!(p1, 47 | 1047 | 1049) {
                    self.raw_vt_intent = true;
                }
            }
            b'H' | b'f' | b'A' | b'B' | b'J' | b'S' | b'T' | b'r' | b'd' => {
                // Row addressing / display erase / scroll: fullscreen
                // intent (13.4b) -- paint nothing, latch the boundary.
                self.raw_vt_intent = true;
            }
            _ => {}
        }
    }

    // --- UTF-8 + the line discipline ----------------------------------------

    fn utf8_byte(&mut self, b: u8) {
        if self.utf8_need == 0 {
            if b < 0x80 {
                self.put_char(b as char);
                return;
            }
            let need = if b & 0xe0 == 0xc0 {
                2
            } else if b & 0xf0 == 0xe0 {
                3
            } else if b & 0xf8 == 0xf0 {
                4
            } else {
                self.put_char('\u{fffd}');
                return;
            };
            self.utf8[0] = b;
            self.utf8_len = 1;
            self.utf8_need = need;
            return;
        }
        if b & 0xc0 != 0x80 {
            // Broken continuation: emit one replacement, reprocess `b`.
            self.utf8_len = 0;
            self.utf8_need = 0;
            self.put_char('\u{fffd}');
            self.scan_byte(b);
            return;
        }
        self.utf8[self.utf8_len as usize] = b;
        self.utf8_len += 1;
        if self.utf8_len == self.utf8_need {
            let s = &self.utf8[..self.utf8_len as usize];
            match core::str::from_utf8(s) {
                Ok(st) => {
                    if let Some(ch) = st.chars().next() {
                        self.put_char(ch);
                    }
                }
                Err(_) => self.put_char('\u{fffd}'),
            }
            self.utf8_len = 0;
            self.utf8_need = 0;
        }
    }

    fn put_char(&mut self, ch: char) {
        let style = self.style_idx();
        let byte_cap = self.transient_cap();
        if let Some(t) = self.table.as_mut() {
            // Inside a table: cell content appends (no column discipline);
            // padding between cells is the plain realization -- dropped. The
            // per-cell char cap AND the whole-table byte budget both bound it.
            if t.in_cell && t.cell.len() < MAX_CELL_CHARS && t.bytes < byte_cap {
                t.cell.push(TCell {
                    ch: if ch < ' ' { ' ' } else { ch },
                    style,
                    rest: false,
                });
                t.bytes = t.bytes.saturating_add(core::mem::size_of::<TCell>());
            }
            return;
        }
        // Soft-wrap a pathological single line (no newline): flushing it
        // charges its cost + advances toward the per-block line cap, so the
        // budget/eviction machinery can bound an endless line (else `self.line`
        // grows until the heap dies). MAX_LINE_CELLS == the CUF/CHA clamps, so
        // a cursor-positioned write never trips this early.
        if self.col >= MAX_LINE_CELLS {
            self.flush_line();
        }
        if self.col < self.line.len() {
            self.line[self.col] = TCell { ch, style, rest: false };
        } else {
            while self.line.len() < self.col {
                self.line.push(TCell { ch: ' ', style, rest: false });
            }
            self.line.push(TCell { ch, style, rest: false });
        }
        self.col += 1;
    }

    fn newline(&mut self) {
        if self.table.is_some() {
            return; // row separation is structural, not textual
        }
        if self.line.is_empty() {
            self.col = 0;
            // PL-1b: a blank line inside a pre is a verbatim blank pre line
            // (the accumulator, cap-bounded); outside, a charged empty Line.
            let cap = self.max_lines_per_block;
            if let Some(pre) = self.pre.as_mut() {
                if pre.len() < cap {
                    pre.push(Line::framed(Vec::new(), self.pre_episode));
                }
                return;
            }
            // A blank line is content: keep it as an empty Line item -- and
            // charge it: a million empty lines is a million items. Inside an
            // aside it is the passage's paragraph break.
            let cost = ITEM_OVERHEAD;
            self.open.cost += cost;
            self.stored_cost += cost;
            Rc::make_mut(&mut self.open.items).push(Item::Line(Line::framed(Vec::new(), self.aside)));
            self.enforce_block_cap();
            return;
        }
        self.flush_line();
    }

    /// Intern the current pen+span state as a style index in the OPEN block.
    fn style_idx(&mut self) -> u16 {
        let s = Style {
            fg: self.pen.fg,
            bg: self.pen.bg,
            attrs: self.pen.attrs,
            em: self.em_stack.last().copied().unwrap_or(EM_NONE),
            obj: self.obj_stack.last().copied().unwrap_or(0),
            hdr: self.hdr,
        };
        if s.annotated() {
            self.annotate_open();
        }
        self.intern_style(s)
    }

    /// Intern an explicit style as an index in the OPEN block: dedup on the hot
    /// tail, linear scan under the cap, then degrade-to-last past it (bounds
    /// memory + keeps the index in u16; a truecolor-gradient spam otherwise
    /// scans a growing table per char, and reaching thousands of distinct
    /// styles in one block is hostile). Shared by the pen path (`style_idx`) and
    /// the KT-1.5 ScrollOff ingest (`push_scrolled_rows`, a pre-styled vt::Cell).
    fn intern_style(&mut self, s: Style) -> u16 {
        self.open.intern(s)
    }

    /// KT-1.5 (HALCYON 14.11.2): ingest ScrollOff rows -- lines that left the top
    /// of a tile's live grid -- as history. Each row is a finished screen line
    /// of pre-styled `vt::Cell`s (the kaua-term already ran the VT); intern each
    /// cell's style into the block it lands in and append the row as a `Line`,
    /// mirroring `flush_line`'s cost accounting so the block-cap / eviction
    /// machinery bounds a tile that scrolls forever.
    ///
    /// A row leaves the screen long after it was written, and its zone may
    /// have ended since: it lands in its OWN zone's block (`landing`), so that
    /// a command's output is one piece and its badge stands under it.
    ///
    /// H-4d: each cell's span (`vt::Cell.span` -> `spans`) gives the block it
    /// was written in and the em / obj / hdr. A row whose own block takes no
    /// more rows lands in a later one; the obj is then COPIED into that block
    /// (`local_obj`), keeping every block self-contained (its Line styles index
    /// its own obj table, the console's invariant every run/menu consumer
    /// relies on).
    pub fn push_scrolled_rows(&mut self, rows: &[Vec<vt::Cell>], wrapped: &[bool], spans: &SpanMap) {
        for (i, row) in rows.iter().enumerate() {
            self.rows_scrolled += 1;
            self.rows_shed = self.rows_shed.saturating_sub(1);
            // PL-3: a soft-wrapped grid row is half of a logical line the grid
            // broke at `cols` (often mid-word, s5). Accumulate the raw cells
            // until a row that did NOT wrap ends the logical line, then
            // finalize it as ONE Line so the flow layout re-wraps at word
            // boundaries. Raw vt::Cells, not interned TCells: their style is
            // self-contained (no block-relative index), so a block change
            // mid-line -- a frozen open block, or an inline obj / zone frame
            // arriving as a Control record between two ScrollOff records --
            // interns cleanly into whatever block the line lands in at finalize
            // (the straddle case local_obj already copies the obj across).
            self.scroll_pending.extend_from_slice(row);
            // A logical line that soft-wraps forever (no LF) is hard-split at
            // MAX_LINE_CELLS, the same clamp the feed path uses, so a
            // pathological stream cannot grow the held fragment unbounded.
            let ends = !wrapped.get(i).copied().unwrap_or(false);
            if ends || self.scroll_pending.len() >= MAX_LINE_CELLS {
                self.finalize_scroll_pending(spans);
            }
        }
        if !rows.is_empty() {
            self.seq = self.seq.wrapping_add(1);
        }
    }

    /// Record a logical line a scroll-off finalized: its rows end at the
    /// present `rows_scrolled`, and it is at `at`.
    fn note_scroll_line(&mut self, at: LineAt) {
        self.scroll_lines.push_back(ScrollLine { at, end: self.rows_scrolled });
        self.scroll_end = self.rows_scrolled;
        if self.scroll_lines.len() > SCROLL_LINES_MAX {
            if let Some(old) = self.scroll_lines.pop_front() {
                self.scroll_base = old.end;
            }
        }
    }

    /// The history line that the row numbered `a` (the screen's first row has
    /// the number `first_row()`) is part of now.
    /// None while it has not come, or is held as half of a line. A row older
    /// than the lines remembered is taken for the oldest of them.
    pub fn landed(&self, a: u64) -> Option<LineAt> {
        if a >= self.scroll_end {
            return None;
        }
        let i = if a < self.scroll_base { 0 } else { self.scroll_lines.partition_point(|l| l.end <= a) };
        self.scroll_lines.get(i).map(|l| l.at)
    }

    /// The block, by its place (`frozen.len()` = the open one), that the next
    /// row to leave the screen lands in: the first at or behind its own zone's
    /// and at or behind the last that has rows -- rows leave in the order they
    /// were written, so the history stays in that order too. A block that a
    /// continuation follows is full. A row without a tag follows the row before
    /// it, and a program can write such rows for as long as it runs: empty lines,
    /// and `text` whose tag is no longer known, for frames enough came after it.
    /// So a block at its caps takes what was on the screen when its zone ended:
    /// rows with a tag, and empty ones, no more of them than a screen has. A
    /// zone-less block that was dropped at its freeze leaves its rows to the
    /// next one, and so does a block that a reader has too, when there is no memory
    /// to copy its lists for them (`aside`): that many bytes at once are not to be
    /// had else, and the session would end for them.
    /// With it the room for that copy, to be held until it is made.
    fn landing(&self, owner: Option<u64>, text: bool) -> (usize, Option<crate::aside::Room>) {
        let room = core::cell::Cell::new(None);
        let at = self.place_for(owner, text, |at| match self.frozen.to_copy(at) {
            0 => true,
            bytes => {
                let had = crate::aside::for_row(bytes);
                let is = had.is_some();
                room.set(had);
                is
            }
        });
        (at, room.into_inner())
    }

    /// `landing`, for what a block takes if `has_room`.
    fn place_for(&self, owner: Option<u64>, text: bool, has_room: impl Fn(usize) -> bool) -> usize {
        let n = self.frozen.len();
        if !self.open.items.is_empty() {
            return n;
        }
        let mut at = self.frozen.iter().rposition(|b| !b.items.is_empty()).unwrap_or(0);
        while at < n
            && (self.frozen[at].id < owner.unwrap_or(0)
                || self.block_at(at + 1).continuation
                || (self.frozen[at].late >= SCREEN_ROWS_MOST || owner.is_none() && text) && self.at_its_caps(&self.frozen[at])
                || !has_room(at))
        {
            at += 1;
        }
        at
    }

    fn block_at(&self, at: usize) -> &Block {
        self.frozen.get(at).unwrap_or(&self.open)
    }

    /// The block at `at`, to change what is beside its lists.
    fn block_at_mut(&mut self, at: usize) -> &mut Block {
        self.frozen.own(at, false).unwrap_or(&mut self.open)
    }

    /// The block at `at`, for a row to land in it. That copies the lists that a still copy
    /// has too: `landing` has asked for the memory.
    fn block_for_a_row(&mut self, at: usize) -> &mut Block {
        self.frozen.own(at, true).unwrap_or(&mut self.open)
    }

    /// Whether block `id` is a part of the zone that the block at `at` belongs
    /// to and goes on: that block, or one it continues.
    fn same_zone(&self, mut at: usize, id: u64) -> bool {
        while self.block_at(at).id > id && self.block_at(at).continuation && at > 0 {
            at -= 1;
        }
        self.block_at(at).id == id
    }

    /// A zone has ONE class, in a tile also when it is kept in several blocks.
    /// The part at `at` just took an annotation: the parts before and behind it
    /// have it too, or have it already.
    fn annotate_zone(&mut self, at: usize) {
        fn mark(b: &mut Block) -> bool {
            let new = !b.annotated_own;
            b.annotated_own = true;
            b.rev = b.rev.wrapping_add(new as u32);
            new
        }
        if !mark(self.block_at_mut(at)) || !self.cells_mode {
            return;
        }
        let mut i = at;
        while i > 0 && self.block_at(i).continuation && mark(self.block_at_mut(i - 1)) {
            i -= 1;
        }
        let mut i = at;
        while i < self.frozen.len() && self.block_at(i + 1).continuation && mark(self.block_at_mut(i + 1)) {
            i += 1;
        }
    }

    /// The program that writes now uses the document's means: its whole zone is
    /// a document, from the frame on, wherever its rows are.
    fn annotate_open(&mut self) {
        self.annotate_zone(self.frozen.len());
    }

    /// Intern the pending soft-wrapped logical line into the block it lands in
    /// as one Line and clear it, mirroring the old per-row cost accounting so
    /// the block-cap / eviction machinery still bounds a tile that scrolls
    /// forever. No-op when nothing is pending.
    fn finalize_scroll_pending(&mut self, spans: &SpanMap) {
        if self.scroll_pending.is_empty() {
            return;
        }
        let mut raw = core::mem::take(&mut self.scroll_pending);
        trim_untagged_tail(&mut raw);
        // The zone this row belongs to: the block its first tagged cell
        // names. A row of the zone it lands in is that zone's own content (its
        // annotation counts); a row of another -- its own block was dropped,
        // evicted or forgotten -- renders there, but carries ITS zone's class
        // and annotates nothing. Decided BEFORE this row's styles are interned.
        let owner = raw.iter().find_map(|c| spans.get(c.span).map(|t| t.block));
        self.above = owner.unwrap_or(self.above);
        let (at, _room) = self.landing(owner, !raw.is_empty());
        self.settle_badges(self.above, at);
        let own = owner.is_some_and(|id| self.same_zone(at, id));
        // An owner that resolves to no block, and a row that no zone wrote,
        // are RAW, as on the live screen -- never the class of the zone they
        // land in (the scale round's F7).
        let foreign_class = match owner {
            Some(_) if own => None,
            Some(id) => Some(self.block_by_id(id).map_or(LineClass::Raw, |b| b.class())),
            None => Some(LineClass::Raw),
        };
        // (source block, obj) -> the index in the landing block. A map, not a
        // scan: a cell naming a distinct frozen obj must not pay O(n) (the
        // H-arc round-1 audit, B-F3). One push at the end, so the block cannot
        // change mid-loop and no reset is needed.
        let mut remap: BTreeMap<(u64, u16), u16> = BTreeMap::new();
        let mut cells: Vec<TCell> = Vec::with_capacity(raw.len());
        let mut annotated = false;
        let styles_before = self.block_at(at).styles.len();
        for (i, c) in raw.iter().enumerate() {
            let tag = spans.get(c.span).unwrap_or_default();
            let obj = self.local_obj(at, tag, &mut remap);
            let st = Style {
                fg: c.fg,
                bg: c.bg,
                attrs: c.attrs,
                em: tag_style_em(tag.em),
                obj,
                hdr: tag_style_hdr(tag.hdr),
            };
            annotated |= own && st.annotated();
            let style = self.block_for_a_row(at).intern(st);
            cells.push(TCell { ch: c.ch, style, rest: vt::no_text(&raw, i) });
        }
        let mut cost = cells.len() * core::mem::size_of::<TCell>() + ITEM_OVERHEAD;
        // The open block's styles are charged at its freeze.
        if at < self.frozen.len() {
            cost += (self.block_at(at).styles.len() - styles_before) * core::mem::size_of::<Style>();
        }
        // Cells mode rebuilds the structure the frames announced (a rule, a
        // pre line, a table row) from the tags; the byte-fed console already
        // captured its structure from the stream and takes the plain line.
        let shape = row_shape(&raw, spans);
        let spec = self.table_spec_for(shape.serial);
        let episode = self.block_episode(shape);
        let mut last_rule = self.last_rule_serial;
        // A prompt line keeps its class wherever it lands; another zone's row
        // keeps that zone's class; the zone's own row inherits (the block's
        // class, decided by its OWN annotation).
        let class = if shape.prompt {
            LineClass::Prompt
        } else {
            foreign_class.unwrap_or(LineClass::Inherit)
        };
        let late = u32::from(at < self.frozen.len());
        let b = self.block_for_a_row(at);
        b.late = b.late.saturating_add(late);
        // A screen of rows at most lands in a block that is frozen: most blocks of
        // a tile get all they have like that, a line or two, and pay for no more.
        let items = Rc::make_mut(&mut b.items);
        if late > 0 {
            items.reserve_exact(1);
        }
        // The line lands at the end: a new item, or the last one grown (a pre
        // line, a table row).
        let before = items.len();
        let (item, row) = place_tagged_line(
            items,
            cells,
            &raw,
            shape,
            spec.as_ref().map(|s| (s.0, s.1.as_slice(), s.2)),
            episode,
            class,
            spans,
            &mut last_rule,
        );
        b.rev = b.rev.wrapping_add(1);
        // A rule before the line, a new table or `pre`, the cells of a row.
        cost += (b.items.len() - before).saturating_sub(1) * ITEM_OVERHEAD;
        cost += match b.items.get(item) {
            Some(Item::Table(t)) => {
                let new = if item >= before { TABLE_OVERHEAD } else { 0 };
                new + t.rows.get(row).map_or(0, |r| r.len() * CELL_OVERHEAD)
            }
            Some(Item::Pre(_)) if item >= before => core::mem::size_of::<Line>() + HEAP_BLOCK,
            _ => 0,
        };
        b.cost += cost;
        self.stored_cost += cost;
        let landed = LineAt { block: self.block_at(at).id, item, row };
        if annotated {
            self.annotate_zone(at);
        }
        self.note_scroll_line(landed);
        self.last_rule_serial = last_rule;
        if at == self.frozen.len() {
            self.enforce_block_cap();
            self.cut_tile_block();
        } else {
            self.enforce_budget();
        }
    }

    /// A tile lays the last block with rows again for every row that lands in
    /// it, so a zone's rows are kept in short blocks. Cut only behind a plain
    /// line of text and between the zone's spans: no table, `pre`, `aside` or
    /// deck is torn, and no annotation is lost at the freeze. Where that never
    /// comes the block grows to its caps.
    fn cut_tile_block(&mut self) {
        let plain = |b: &Block| match b.items.last() {
            Some(Item::Line(l)) if l.episode == 0 => l
                .cells
                .first()
                .and_then(|c| b.styles.get(c.style as usize))
                .is_some_and(|st| st.hdr == 0 && st.em != EM_DIM),
            _ => false,
        };
        if self.cells_mode
            && self.open.items.len() >= TILE_LINES_PER_BLOCK
            && self.em_stack.is_empty()
            && self.obj_stack.is_empty()
            && self.hdr == 0
            && self.table.is_none()
            && !self.held()
            && plain(&self.open)
        {
            self.freeze_open(self.open.kind, true);
        }
    }

    /// The spec of the table a cell with `serial` was written inside (cells
    /// mode): the most recent open at or before the serial that had not
    /// closed by it. Copied out (the caller then mutates `self`).
    fn table_spec_for(&self, serial: u32) -> Option<(u32, Vec<u8>, bool)> {
        self.table_specs
            .iter()
            .rev()
            .find(|s| s.open_serial <= serial && serial <= s.close_serial)
            .map(|s| (s.open_serial, s.cols.clone(), s.hdr))
    }

    /// The episode of a rebuilt line written inside a `pre` or an `aside`
    /// (cells mode): the open serial of the most recent such block open at or
    /// before the line's serial and not closed by it -- `UNKNOWN_EPISODE` once
    /// the registry has let that block go. 0 outside both.
    fn block_episode(&self, shape: RowShape) -> u32 {
        if !(shape.pre || shape.aside) {
            return 0;
        }
        self.block_specs
            .iter()
            .rev()
            .find(|s| s.aside == shape.aside && s.open_serial <= shape.serial && shape.serial <= s.close_serial)
            .map_or(UNKNOWN_EPISODE, |s| s.open_serial)
    }

    /// PL-3: force any in-flight soft-wrapped ScrollOff line to finalize --
    /// when the producer reports that row 0 no longer continues it (the
    /// CellDiff's `top_continues` clearing on the normal screen: row 0 was
    /// restarted, so the fragment is complete as it stands). No-op when
    /// nothing is pending.
    pub fn flush_scroll_pending(&mut self, spans: &SpanMap) {
        if !self.scroll_pending.is_empty() {
            self.finalize_scroll_pending(spans);
            self.seq = self.seq.wrapping_add(1);
        }
    }

    /// PL-4: build the LIVE grid as a transient block for the normal-mode
    /// proportional render. Joins the grid's soft-wrapped rows into logical
    /// lines (using `wrapped`, the CellDiff snapshot), interns each cell's span
    /// (obj / em / hdr, the obj COPIED from its source block -- frozen or open)
    /// into the transient block's own tables, and returns it plus, per grid row,
    /// the `(logical-line item index, starting column in that line)` so the
    /// caller maps a grid row / cursor / obj-run back to its proportional
    /// position (the program's caret, a click's cell). READ-ONLY -- a
    /// per-frame render, never history, so nothing here mutates the transcript
    /// (the obj-copy and style-intern build fresh transient tables, unlike
    /// `finalize_scroll_pending` which writes into the row's own block).
    pub fn live_block(
        &self,
        grid_cells: &[vt::Cell],
        cols: usize,
        rows: usize,
        wrapped: &[bool],
        spans: &SpanMap,
        top_continues: bool,
    ) -> (Block, Vec<(usize, usize, usize)>) {
        struct Pending<'a> {
            raw: Cow<'a, [vt::Cell]>,
            cells: Vec<TCell>,
            src: Option<u64>,
        }
        // Pass 1: the logical lines -- soft-wrapped grid rows joined -- each
        // with its raw cells and its source zone (the first tagged cell's
        // block). The rows of one lie beside each other in the grid, so its
        // cells are the grid's own. `prov` provisionally maps a grid row to
        // its LINE index and
        // start column; it is patched to the (ITEM, ROW) address once the
        // lines are placed (a pre line or a table row joins an item an
        // earlier line started, so the item alone would name the FIRST row
        // of every rebuilt structure). The live grid straddles zones, so each line is classed
        // from its zone: a prompt zone's line is the prompt; a zone with any
        // Beacon structure -- in the cells still on the grid (the tags) or in
        // its scrolled-off part (the block's own styles/items) -- is a
        // document; a zone with none, or a cell no frame ever tagged (a plain
        // tile), is raw terminal content. One late annotation classes every
        // line of its zone alike.
        let mut lines: Vec<Pending<'_>> = Vec::with_capacity(rows);
        let mut prov: Vec<(usize, usize, usize)> = Vec::with_capacity(rows);
        let mut zone_tagged: BTreeMap<u64, bool> = BTreeMap::new();
        // A line straddling the scrollback edge: its head scrolled off as a
        // soft-wrapped fragment (held in `scroll_pending`, not yet a line)
        // while its tail is still row 0. While the producer says row 0
        // continues that fragment, the head seeds the first live line, so
        // the line renders whole instead of as a tail beginning mid-word;
        // `prov` then places row 0 after the head's cells.
        let mut head: &[vt::Cell] = if top_continues { &self.scroll_pending } else { &[] };
        let mut line_of = |head: &[vt::Cell], from: usize, to: usize| {
            let at = |r: usize| (r * cols).min(grid_cells.len());
            let grid = &grid_cells[at(from)..at(to)];
            let mut src = None;
            for tag in head.iter().chain(grid).filter_map(|c| spans.get(c.span)) {
                src = src.or(Some(tag.block));
                let e = zone_tagged.entry(tag.block).or_insert(false);
                *e |= tag.obj != 0 || tag.em != 0 || tag.hdr != 0;
            }
            // The grid's never-written tail is no part of the line.
            let raw = if head.is_empty() {
                Cow::Borrowed(without_untagged_tail(grid))
            } else {
                let mut joined = [head, grid].concat();
                trim_untagged_tail(&mut joined);
                Cow::Owned(joined)
            };
            Pending { raw, cells: Vec::new(), src }
        };
        let mut from = 0;
        for r in 0..rows {
            prov.push((lines.len(), usize::MAX, head.len() + (r - from) * cols));
            // A row that did NOT autowrap ends the logical line.
            if !wrapped.get(r).copied().unwrap_or(false) {
                lines.push(line_of(head, from, r + 1));
                (head, from) = (&[], r + 1);
            }
        }
        // A trailing soft-wrapped row (the grid ends mid-logical-line) still lays.
        if from < rows || !head.is_empty() {
            lines.push(line_of(head, from, rows));
        }
        // Intern each line's cells
        // into the transient block's own tables: the obj COPIED from its
        // source block (frozen or open), deduped through remap -- an evicted
        // source or a full table yields 0 (a run that lost its object, never
        // a wrong one), the local_obj discipline; the style through the
        // intern_style discipline (hot tail, capped scan, degrade to last).
        let mut styles: Vec<Style> = Vec::new();
        let mut objs: Vec<Obj> = Vec::new();
        let mut remap: BTreeMap<(u64, u16), u16> = BTreeMap::new();
        for l in lines.iter_mut() {
            l.cells.reserve_exact(l.raw.len());
            for (i, c) in l.raw.iter().enumerate() {
                let tag = spans.get(c.span).unwrap_or_default();
                let obj = if tag.obj == 0 {
                    0
                } else if let Some(&idx) = remap.get(&(tag.block, tag.obj)) {
                    idx
                } else {
                    let idx = match self.source_obj(tag.block, tag.obj) {
                        None => 0,
                        Some(_) if objs.len() >= MAX_OBJS_PER_BLOCK => 0,
                        Some(o) => {
                            objs.push(o.clone());
                            objs.len() as u16
                        }
                    };
                    remap.insert((tag.block, tag.obj), idx);
                    idx
                };
                let st = Style {
                    fg: c.fg,
                    bg: c.bg,
                    attrs: c.attrs,
                    em: tag_style_em(tag.em),
                    obj,
                    hdr: tag_style_hdr(tag.hdr),
                };
                let style = if styles.last() == Some(&st) || styles.len() >= MAX_STYLES_PER_BLOCK {
                    (styles.len() - 1) as u16
                } else if let Some(i) = styles.iter().position(|s| *s == st) {
                    i as u16
                } else {
                    styles.push(st);
                    (styles.len() - 1) as u16
                };
                l.cells.push(TCell { ch: c.ch, style, rest: vt::no_text(&l.raw, i) });
            }
        }
        // Pass 2: class each line from its zone and place it -- a rule before
        // it, a pre line into the open pre, a table row into its table, else
        // a plain line -- patching `prov` to the item each line landed in.
        let mut zone_class: BTreeMap<u64, LineClass> = BTreeMap::new();
        let mut items: Vec<Item> = Vec::new();
        let mut line_item: Vec<(usize, usize)> = Vec::with_capacity(lines.len());
        let mut last_rule = self.last_rule_serial;
        // The badges of the commands whose rows are still here, or stand
        // between rows that are: each behind its zone's last line.
        let first_zone = lines.first().map(|l| l.src.unwrap_or(self.above));
        let blocks = self.frozen.iter().chain(core::iter::once(&self.open));
        let here = blocks.filter(|b| first_zone.is_some_and(|z| b.id >= z));
        let mut failed = (self.loose.iter().copied())
            .chain(here.filter_map(|b| b.failed().map(|code| (b.id, code))))
            .peekable();
        let mut badges: Vec<(usize, i64)> = Vec::new();
        for l in lines.into_iter() {
            while let Some((_, code)) = failed.next_if(|f| l.src.is_some_and(|z| f.0 < z)) {
                badges.push((items.len(), code));
            }
            let shape = row_shape(&l.raw, spans);
            // The prompt axis rides the tag (TAG_PROMPT); the document/raw
            // axis is per zone: any annotation among the zone's tags, or in
            // its block's scrolled-off part.
            let class = match l.src {
                _ if shape.prompt => LineClass::Prompt,
                None => LineClass::Raw,
                Some(id) => *zone_class.entry(id).or_insert_with(|| {
                    let blk = self.block_by_id(id);
                    match blk {
                        _ if zone_tagged.get(&id).copied().unwrap_or(false) => LineClass::Doc,
                        Some(b) if b.annotated() => LineClass::Doc,
                        _ => LineClass::Raw,
                    }
                }),
            };
            let spec = self.table_spec_for(shape.serial);
            let episode = self.block_episode(shape);
            let idx = place_tagged_line(
                &mut items,
                l.cells,
                &l.raw,
                shape,
                spec.as_ref().map(|s| (s.0, s.1.as_slice(), s.2)),
                episode,
                class,
                spans,
                &mut last_rule,
            );
            line_item.push(idx);
        }
        badges.extend(failed.map(|(_, code)| (items.len(), code)));
        let last = (items.len().saturating_sub(1), usize::MAX);
        for p in prov.iter_mut() {
            let (item, row) = line_item.get(p.0).copied().unwrap_or(last);
            p.0 = item;
            p.1 = row;
        }
        let b = Block {
            badges,
            first_zone,
            ..Block::passing(BlockKind::Foreign, items, styles, objs, false)
        };
        (b, prov)
    }

    /// The index, in the block at `at`, of a tagged obj: its own when the tag's
    /// block IS that block; else the obj is copied in once (the remap cache)
    /// at the same cost the wire's obj-open charges. An evicted source block
    /// or a full table yields 0 -- a run that lost its object, never a wrong
    /// one.
    fn local_obj(&mut self, at: usize, tag: SpanTag, remap: &mut BTreeMap<(u64, u16), u16>) -> u16 {
        if tag.obj == 0 {
            return 0;
        }
        if tag.block == self.block_at(at).id {
            return tag.obj;
        }
        if let Some(&idx) = remap.get(&(tag.block, tag.obj)) {
            return idx;
        }
        let idx = match self.source_obj(tag.block, tag.obj).cloned() {
            None => 0,
            Some(_) if self.block_at(at).objs.len() >= MAX_OBJS_PER_BLOCK => 0,
            Some(o) => {
                let bytes = OBJ_OVERHEAD + o.ty.len() + o.refv.len();
                self.stored_cost += bytes;
                let b = self.block_for_a_row(at);
                b.cost += bytes;
                Rc::make_mut(&mut b.objs).push(o);
                b.objs.len() as u16
            }
        };
        remap.insert((tag.block, tag.obj), idx);
        idx
    }

    /// H-4d: the span state after the last feed, as the tag for the cells
    /// the producer writes next (the tile notes it under the frame's serial).
    pub fn span_tag(&self) -> SpanTag {
        let mut em = self.em_stack.last().copied().unwrap_or(EM_NONE) & TAG_EM_MASK;
        let mut hdr = self.hdr & HDR_MASK;
        // The structure bits a frame-fed tile rebuilds from (the byte-fed
        // console never notes tags, so they cost it nothing).
        if self.pre.is_some() {
            em |= TAG_PRE;
        }
        if self.aside != 0 {
            hdr |= TAG_ASIDE;
        }
        if let Some(t) = self.table.as_ref() {
            if t.in_cell {
                em |= TAG_CELL;
                hdr |= t.col.min(15) << 3;
                if t.hdr && t.rows.is_empty() {
                    em |= TAG_ROW_HDR;
                }
            }
        }
        if self.rule_pending {
            em |= TAG_RULE;
        }
        if self.open.kind == BlockKind::Prompt {
            em |= TAG_PROMPT;
        }
        SpanTag {
            block: self.open.id,
            obj: self.obj_stack.last().copied().unwrap_or(0),
            em,
            hdr,
        }
    }

    /// KT-1: feed one Beacon frame from a tile, stamped with the serial its
    /// following cells carry. Sets the frame context the structure tags need
    /// (`cur_serial`).
    pub fn feed_frame(&mut self, frame: &[u8], serial: u32) {
        self.cur_serial = serial;
        self.feed(frame);
    }

    /// The serial of the `rule` frame whose episode is open (cells mode):
    /// the tile ends it when it sees cells written after that frame.
    pub fn rule_open(&self) -> Option<u32> {
        if self.rule_pending {
            Some(self.rule_serial)
        } else {
            None
        }
    }

    /// KT-1: the tile saw cells written after the open rule frame -- the
    /// line the rule precedes now exists, so later frames stop carrying it.
    /// (Ending it on an OP instead loses a rule the frames close over --
    /// `rule` then `/zone` -- and double-places one whose text line is
    /// followed by an inline open: no op can tell whether text was written.)
    pub fn end_rule(&mut self) {
        self.rule_pending = false;
    }

    /// The serial of the last frame.
    pub fn last_serial(&self) -> u32 {
        self.cur_serial
    }

    /// What the blocks are charged, summed anew: `stored_cost` says the same.
    #[cfg(test)]
    pub(crate) fn summed_cost(&self) -> usize {
        self.frozen.iter().chain([&self.open]).chain(self.husks.iter().map(|h| &h.block)).map(|b| b.cost).sum()
    }

    /// Cells mode: the serial from which on a cell is text of the open block,
    /// while none was seen. Only a zone-less block asks: a mark that comes
    /// before any text of it belongs to the block before it.
    pub fn unwritten_since(&self) -> Option<u32> {
        (self.cells_mode && self.open.kind == BlockKind::Foreign && !self.open_written).then_some(self.open_serial)
    }

    /// The tile saw such a cell.
    pub fn note_text(&mut self) {
        self.open_written = true;
    }

    /// KT-1: this transcript is fed FRAMES only -- the text arrives as grid
    /// cells (ScrollOff rows + the live grid) tagged with the frame serials.
    /// Tables, pre blocks and rules are then REBUILT from the tagged cells
    /// (`place_tagged_line`) instead of captured from a byte stream the tile
    /// never sees.
    pub fn set_cells_mode(&mut self, on: bool) {
        self.cells_mode = on;
        self.open.from_cells = on;
    }

    /// The block with id `id` -- the open one, a frozen one, or the husk a
    /// forget kept of it (HALCYON 14.13); None once evicted.
    pub fn block_by_id(&self, id: u64) -> Option<&Block> {
        if self.open.id == id {
            Some(&self.open)
        } else {
            self.frozen
                .iter()
                .find(|b| b.id == id)
                .or_else(|| self.husk(id).map(|h| &h.block))
        }
    }

    /// The husk a forget kept of block `id` (the store is in id order).
    fn husk(&self, id: u64) -> Option<&Husk> {
        let i = self.husks.binary_search_by_key(&id, |h| h.block.id).ok()?;
        self.husks.get(i)
    }

    /// Obj `obj` (idx+1) of block `id`, wherever the block lives: open,
    /// frozen, or the husk a forget kept, which holds only the objects the
    /// live screen named.
    fn source_obj(&self, id: u64, obj: u16) -> Option<&Obj> {
        let i = (obj as usize).checked_sub(1)?;
        if self.open.id == id {
            return self.open.objs.get(i);
        }
        if let Some(b) = self.frozen.iter().find(|b| b.id == id) {
            return b.objs.get(i);
        }
        self.husk(id)?.obj(obj)
    }

    /// Every object the transcript still holds, as (type, ref): the open
    /// block's, the frozen blocks' and the husks'.
    pub fn objs(&self) -> impl Iterator<Item = (&str, &str)> {
        self.open
            .objs
            .iter()
            .chain(self.frozen.iter().flat_map(|b| b.objs.iter()))
            .chain(
                self.husks
                    .iter()
                    .flat_map(|h| h.objs.iter().map(|(_, o)| o)),
            )
            .map(|o| (&*o.ty, &*o.refv))
    }

    /// The (type, resolved ref) of obj `obj` (idx+1) in block `id`.
    pub fn obj_in_block(&self, id: u64, obj: u16) -> Option<(&str, &str)> {
        let o = self.source_obj(id, obj)?;
        Some((&*o.ty, &*o.refv))
    }

    /// Re-budget a live transcript (a session shares one scrollback budget
    /// across its tiles, so each tile's share moves as tiles come and go).
    /// Enforced NOW, not at the next push: a QUIET tile never pushes, so a
    /// lazy cap would let it keep its whole old share indefinitely and the
    /// session's retained sum would grow as the budget times the harmonic
    /// number of the tile count. The open block freezes if it alone exceeds
    /// the new open cap, so the eviction loop can reach it.
    pub fn set_max_cost(&mut self, max_cost: usize) {
        if max_cost == self.max_cost {
            return;
        }
        self.max_cost = max_cost;
        // One that stands still is cut for a share that is too small for it, and not for another one.
        if !self.stands_still() || self.counted() > max_cost {
            self.max_open_cost = open_cap(self.max_cost());
        }
        let was = self.blocks_dropped;
        self.enforce_block_cap();
        self.enforce_budget();
        if self.stands_still() && self.blocks_dropped != was {
            self.stand_here();
        }
        self.seq = self.seq.wrapping_add(1);
    }

    /// For as long as there is no memory for more the history has no more than what is there
    /// already, or [`STILL_MIN_COST`]. A reader takes nothing of that: what they hold beside it there
    /// was memory for, and it counts against the share alone. Nothing goes when it begins.
    pub fn stand_still(&mut self, is: bool) {
        self.still_cost = usize::MAX;
        if is {
            self.stand_here();
        } else {
            self.max_open_cost = open_cap(self.max_cost);
        }
        self.enforce_budget();
        self.seq = self.seq.wrapping_add(1);
    }

    fn stands_still(&self) -> bool {
        self.still_cost != usize::MAX
    }

    /// It has what it has now, and not again what has gone from it otherwise than for new rows: that memory
    /// is somebody else's by now. [`Transcript::set_max_cost`] would freeze an open block that is
    /// past the smaller cap and evict for what the freeze adds; here it freezes at its next line, and
    /// then the oldest goes for it.
    fn stand_here(&mut self) {
        self.still_cost = self.still_cost.min(self.stored_cost.max(STILL_MIN_COST));
        self.max_open_cost = open_cap(self.max_cost()).max(self.open.cost + 1);
    }

    /// This transcript's current content budget (its share of the session
    /// scrollback budget, or what it has while it stands still). The caller bounds an inline-media raster against it
    /// (I-47 F1): `enforce_budget` never evicts the last frozen block, so a
    /// single image block CAN exceed `max_cost` -- the caller must refuse an
    /// oversized image at inject so K image-panes cannot aggregate past the
    /// shared budget into a compositor OOM.
    pub fn max_cost(&self) -> usize {
        self.max_cost.min(self.still_cost)
    }

    /// The per-tile cap on the pre/table in-progress accumulators (each
    /// uncharged to the block budget until close). HALF the tile's scrollback
    /// share: N tiles -- each share = SESSION_SCROLLBACK_BUDGET/N -- hold at
    /// most SESSION_SCROLLBACK_BUDGET/2 in transients TOTAL, regardless of tile
    /// count, against a fixed 16 MiB that N tiles multiply into an OOM. Floored
    /// at one open block so an artificially tiny max_cost (a test's
    /// set_max_cost(1)) still admits a small transient; the floor never binds
    /// for a real tile (N <= MAX_PANES keeps max_cost/2 above it).
    fn transient_cap(&self) -> usize {
        (self.max_cost() / 2).max(OPEN_BLOCK_MAX_COST)
    }

    /// The retained cost the budget bounds (the frozen blocks, the open one
    /// and the husks).
    pub fn stored_cost(&self) -> usize {
        self.stored_cost
    }
}

// --- the chunk-boundary holdback -------------------------------------------

/// The open block's byte cap for a budget (see `OPEN_BLOCK_MAX_COST`).
fn open_cap(max_cost: usize) -> usize {
    (max_cost / 8).clamp(1, OPEN_BLOCK_MAX_COST)
}

/// Find the safe parse cut: the start of the escape sequence still OPEN at
/// the buffer end (or len when none is). A last-ESC heuristic is wrong
/// here -- an OSC's ST terminator is itself a later ESC, so cutting at the
/// last ESC can strand the OSC's OPENER unterminated in the head, which
/// the wire parser then rightly drops whole (caught by the byte-by-byte
/// determinism test). So: walk the buffer with a tiny state machine,
/// remembering where the current sequence began. Bounded by the wire caps:
/// an over-long partial flushes through (the parser's own drop /
/// passthrough rules then apply).
fn safe_cut(buf: &[u8]) -> usize {
    #[derive(Clone, Copy, PartialEq)]
    enum S {
        Ground,
        Esc,
        Csi,
        Osc,
        OscEsc,
        Charset,
    }
    let mut st = S::Ground;
    let mut start = 0usize;
    for (i, &b) in buf.iter().enumerate() {
        match st {
            S::Ground => {
                if b == 0x1b {
                    start = i;
                    st = S::Esc;
                }
            }
            S::Esc => {
                st = match b {
                    b'[' => S::Csi,
                    b']' => S::Osc,
                    b'(' | b')' => S::Charset,
                    _ => S::Ground,
                };
            }
            S::Charset => st = S::Ground,
            S::Csi => {
                if (0x40..=0x7e).contains(&b) {
                    st = S::Ground;
                }
            }
            S::Osc => {
                if b == 0x07 {
                    st = S::Ground;
                } else if b == 0x1b {
                    st = S::OscEsc;
                }
            }
            S::OscEsc => {
                st = if b == b'\\' { S::Ground } else { S::Osc };
            }
        }
        if st != S::Ground && i - start > wire::FRAME_MAX + 16 {
            // Over-long partial: stop protecting it; flush through.
            st = S::Ground;
        }
    }
    if st == S::Ground {
        buf.len()
    } else {
        start
    }
}

// ---------------------------------------------------------------------------

#[cfg(test)]
mod tests {
    use super::*;
    use alloc::format;

    #[test]
    fn span_slot_is_16_bytes_and_the_ring_allocates_on_the_first_note() {
        // B-F4: a plain tile costs nothing; a rich one one fixed ring.
        assert_eq!(core::mem::size_of::<SpanSlot>(), 16);
        assert_eq!(SPAN_MAP_BYTES, SPAN_MAP_ENTRIES * 16);
        let mut m = SpanMap::new();
        assert_eq!(m.bytes(), 0);
        assert_eq!(m.get(1), None, "an unallocated ring resolves nothing");
        m.note(0, SpanTag { block: 9, obj: 1, em: 0, hdr: 0 });
        assert_eq!(m.bytes(), 0, "serial 0 is ignored and allocates nothing");
        let tag = SpanTag { block: 7, obj: 3, em: 2, hdr: 1 };
        m.note(5, tag);
        assert_eq!(m.bytes(), SPAN_MAP_BYTES);
        assert_eq!(m.get(5), Some(tag), "the full tag round-trips the packed slot");
        // The full serial validates the slot: a colliding serial reads none,
        // and overwriting the slot retires the old serial.
        assert_eq!(m.get(5 + SPAN_MAP_ENTRIES as u32), None);
        m.note(5 + SPAN_MAP_ENTRIES as u32, SpanTag::default());
        assert_eq!(m.get(5), None, "a serial that fell off resolves to no span");
        assert_eq!(m.get(5 + SPAN_MAP_ENTRIES as u32), Some(SpanTag::default()));
    }
    use alloc::vec;
    use beacon::wire::Op;

    fn daylight() -> Palette {
        libhalcyon::theme::daylight_palette()
    }

    fn frames(parts: &[FramePart]) -> Vec<u8> {
        let mut out = Vec::new();
        for p in parts {
            match p {
                FramePart::Open(op, args) => wire::open(&mut out, *op, args),
                FramePart::Close(op) => wire::close(&mut out, *op),
                FramePart::Point(op, args) => wire::point(&mut out, *op, args),
                FramePart::Text(t) => out.extend_from_slice(t.as_bytes()),
            }
        }
        out
    }

    enum FramePart<'a> {
        Open(Op, &'a [(&'a str, &'a str)]),
        Close(Op),
        Point(Op, &'a [(&'a str, &'a str)]),
        Text(&'a str),
    }
    use FramePart as F;

    fn line_str(l: &Line) -> String {
        l.cells.iter().map(|c| c.ch).collect()
    }

    #[test]
    fn the_tile_paths_beacon_osc_cap_admits_every_frame_this_scanner_does() {
        // The two renderer paths must agree on what a Beacon frame may be:
        // this scanner (the console path) parses frames up to
        // `beacon::wire::FRAME_MAX`; a tile's kaua-term accumulates the OSC
        // body under the vt's Beacon cap (vt names no beacon dependency, so
        // the equality is pinned here). A body cap below the frame maximum
        // silently dropped long `cmd` marks and long-ref `obj`s on the tile
        // path only.
        assert!(
            vt::OSC_BEACON_MAX >= wire::FRAME_MAX,
            "vt's Beacon OSC cap ({}) is below beacon's frame maximum ({})",
            vt::OSC_BEACON_MAX,
            wire::FRAME_MAX
        );
        assert_eq!(vt::OSC_MAX, OSC_MAX, "the short cap is the transcript's own");
    }

    #[test]
    fn a_raw_cwd_report_body_is_decoded_like_the_scanned_one() {
        // The tile path's `apply_cwd_report` (the body after `7;`, forwarded
        // by a kaua-term) is the SAME decoder the scanner's OSC arm uses:
        // every rejection below matches the scanned test's, and an oversize
        // body is dropped whole here too (the wire's cap is re-checked).
        let mut t = Transcript::new(daylight());
        t.apply_cwd_report(b"file://localhost/lib/aurora");
        assert_eq!(t.cwd(), "/lib/aurora");
        t.apply_cwd_report(b"file:///a%20b");
        assert_eq!(t.cwd(), "/a b");
        t.apply_cwd_report(b"file://otherhost/elsewhere");
        assert_eq!(t.cwd(), "/a b", "another host's report is not ours");
        t.apply_cwd_report(b"file://localhostrelative");
        assert_eq!(t.cwd(), "/a b", "not absolute: rejected");
        t.apply_cwd_report(b"file://localhost/bad%zz");
        assert_eq!(t.cwd(), "/a b", "a malformed escape: rejected");
        t.apply_cwd_report(b"");
        assert_eq!(t.cwd(), "/a b", "an empty body: nothing");
        let mut long: Vec<u8> = Vec::from(&b"file://localhost/"[..]);
        long.extend(core::iter::repeat(b'x').take(300));
        t.apply_cwd_report(&long);
        assert_eq!(t.cwd(), "/a b", "oversize: dropped whole");
    }

    #[test]
    fn osc7_sets_the_session_cwd_and_a_bad_report_changes_nothing() {
        // H-3d: the one foreign OSC the transcript interprets. ST and BEL
        // terminators; percent-decoding; another host is not ours; an
        // oversize body is dropped WHOLE (never truncated into a different
        // path); a control byte rejects the report.
        let mut t = Transcript::new(daylight());
        assert_eq!(t.cwd(), "");
        t.feed(b"\x1b]7;file://localhost/lib/aurora\x1b\\");
        assert_eq!(t.cwd(), "/lib/aurora");
        t.feed(b"before \x1b]7;file:///a%20b\x07 after");
        assert_eq!(t.cwd(), "/a b");
        assert_eq!(
            line_str(&Line::plain(t.pending_line().to_vec())),
            "before  after"
        );
        t.feed(b"\x1b]7;file://otherhost/elsewhere\x1b\\");
        assert_eq!(t.cwd(), "/a b", "another host's report is not ours");
        let mut long: Vec<u8> = Vec::from(&b"\x1b]7;file://localhost/"[..]);
        long.extend(core::iter::repeat(b'x').take(300));
        long.extend_from_slice(b"\x1b\\");
        t.feed(&long);
        assert_eq!(t.cwd(), "/a b", "oversize: dropped whole");
        t.feed(b"\x1b]7;file://localhost/no\x01ctl\x1b\\");
        assert_eq!(t.cwd(), "/a b", "a control byte: rejected");
        t.feed(b"\x1b]7;file://localhost/bad%zz\x1b\\");
        assert_eq!(t.cwd(), "/a b", "a malformed escape: rejected");
        t.feed(b"\x1b]7;file://localhostrelative\x1b\\");
        assert_eq!(t.cwd(), "/a b", "not absolute: rejected");
        // Split across feeds (the byte-at-a-time console): the scanner and
        // its body persist.
        t.feed(b"\x1b]7;file://local");
        t.feed(b"host/split\x1b");
        t.feed(b"\\");
        assert_eq!(t.cwd(), "/split");
    }

    #[test]
    fn the_output_zones_cmd_mark_is_the_running_then_the_last_command() {
        // H-3d: ut marks the accepted line as the output zone's first child;
        // while the zone is open it is the RUNNING command, then the last.
        let mut t = Transcript::new(daylight());
        assert!(t.last_command().is_none());
        t.feed(&frames(&[
            F::Open(Op::Zone, &[("k", "prompt")]),
            F::Text("cora@thyla / $ ls -l\n"),
            F::Close(Op::Zone),
            F::Open(Op::Zone, &[("k", "output")]),
            F::Point(Op::Mark, &[("k", "cmd"), ("text", "ls -l")]),
            F::Text("total 0\n"),
        ]));
        assert_eq!(t.last_command(), Some("ls -l"), "while it runs");
        t.feed(&frames(&[
            F::Point(Op::Mark, &[("k", "exit"), ("code", "0")]),
            F::Close(Op::Zone),
            F::Open(Op::Zone, &[("k", "prompt")]),
            F::Text("cora@thyla / $ "),
        ]));
        assert_eq!(t.last_command(), Some("ls -l"), "after it, until the next");
        t.feed(&frames(&[
            F::Text("make\n"),
            F::Close(Op::Zone),
            F::Open(Op::Zone, &[("k", "output")]),
            F::Point(Op::Mark, &[("k", "cmd"), ("text", "make; echo x%3B")]),
        ]));
        assert_eq!(
            t.last_command(),
            Some("make; echo x%3B"),
            "the wire's escaping is transparent"
        );
        // A cmd mark outside an output zone (a prompt block) is not a command.
        let mut u = Transcript::new(daylight());
        u.feed(&frames(&[
            F::Open(Op::Zone, &[("k", "prompt")]),
            F::Point(Op::Mark, &[("k", "cmd"), ("text", "nope")]),
        ]));
        assert!(u.last_command().is_none());
    }

    fn session_corpus() -> Vec<u8> {
        frames(&[
            F::Text("Thylacine login: cora\n"),
            F::Open(Op::Zone, &[("k", "prompt")]),
            F::Text("cora@thyla / $ ls -l\n"),
            F::Close(Op::Zone),
            F::Open(Op::Zone, &[("k", "output")]),
            F::Open(Op::Table, &[("cols", "lr"), ("hdr", "1")]),
            F::Open(Op::Row, &[]),
            F::Open(Op::Cell, &[]),
            F::Text("NAME"),
            F::Close(Op::Cell),
            F::Text("  "),
            F::Open(Op::Cell, &[]),
            F::Text("SIZE"),
            F::Close(Op::Cell),
            F::Close(Op::Row),
            F::Text("\n"),
            F::Open(Op::Row, &[]),
            F::Open(Op::Cell, &[]),
            F::Open(Op::Obj, &[("type", "path"), ("ref", "/version")]),
            F::Text("version"),
            F::Close(Op::Obj),
            F::Close(Op::Cell),
            F::Text("  "),
            F::Open(Op::Cell, &[]),
            F::Text("42"),
            F::Close(Op::Cell),
            F::Close(Op::Row),
            F::Text("\n"),
            F::Close(Op::Table),
            F::Text("\x1b[31mred error\x1b[0m plain \u{e9}\n"),
            F::Point(Op::Mark, &[("k", "exit"), ("code", "0")]),
            F::Close(Op::Zone),
            F::Open(Op::Zone, &[("k", "prompt")]),
            F::Text("cora@thyla / $ "),
        ])
    }

    fn structure_fingerprint(t: &Transcript) -> String {
        let mut s = String::new();
        for b in t.frozen_blocks().iter() {
            s.push_str(&format!(
                "[{:?} exit={:?} items={} styles={} objs={}]",
                b.kind,
                b.exit,
                b.items.len(),
                b.styles.len(),
                b.objs.len()
            ));
            for it in b.items.iter() {
                match it {
                    Item::Line(l) => {
                        s.push('L');
                        s.push_str(&line_str(l));
                        for c in l.cells.iter() {
                            s.push_str(&format!("{:x}", c.style));
                        }
                    }
                    Item::Table(tb) => {
                        s.push_str(&format!(
                            "T{}r{}h{}",
                            tb.rows.len(),
                            tb.cols.len(),
                            tb.hdr as u8
                        ));
                        for r in tb.rows.iter() {
                            for c in r.iter() {
                                s.push(':');
                                s.extend(c.iter().map(|x| x.ch));
                            }
                        }
                    }
                    Item::Rule => s.push('R'),
                    Item::Image { w, h, .. } => s.push_str(&format!("I{}x{}", w, h)),
                    Item::Pre(lines) => {
                        s.push('P');
                        for l in lines.iter() {
                            s.push('|');
                            s.push_str(&line_str(l));
                        }
                    }
                }
            }
            s.push('|');
        }
        s.push_str(&format!(
            "open[{:?} items={}]",
            t.open_block().kind,
            t.open_block().items.len()
        ));
        s.push_str(&line_str(&Line::plain(t.pending_line().to_vec())));
        s
    }

    #[test]
    fn zones_become_blocks() {
        let mut t = Transcript::new(daylight());
        t.feed(&session_corpus());
        let blocks = t.frozen_blocks();
        assert_eq!(blocks.len(), 3, "foreign login + prompt + output");
        assert_eq!(blocks[0].kind, BlockKind::Foreign);
        assert_eq!(blocks[1].kind, BlockKind::Prompt);
        assert_eq!(blocks[2].kind, BlockKind::Output);
        assert_eq!(
            blocks[2].exit,
            Some(0),
            "the exit mark landed inside the output zone"
        );
        assert_eq!(
            t.open_block().kind,
            BlockKind::Prompt,
            "the next prompt is open"
        );
        assert_eq!(
            line_str(&Line::plain(t.pending_line().to_vec())),
            "cora@thyla / $ "
        );
    }

    #[test]
    fn table_captures_cells_and_drops_padding() {
        let mut t = Transcript::new(daylight());
        t.feed(&session_corpus());
        let out = &t.frozen_blocks()[2];
        let Some(Item::Table(tb)) = out.items.first() else {
            panic!("first output item is the table");
        };
        assert_eq!(tb.cols, vec![b'l', b'r']);
        assert!(tb.hdr);
        assert_eq!(tb.rows.len(), 2);
        assert_eq!(tb.rows[0].len(), 2);
        let name: String = tb.rows[1][0].iter().map(|c| c.ch).collect();
        assert_eq!(name, "version");
        // The obj span covered the name cell's cells.
        let st = out.styles[tb.rows[1][0][0].style as usize];
        assert!(st.obj > 0, "name cell is an obj span");
        let o = &out.objs[(st.obj - 1) as usize];
        assert_eq!((&*o.ty, &*o.refv), ("path", "/version"));
        // The padding between cells never became content.
        for r in tb.rows.iter() {
            for c in r.iter() {
                let s: String = c.iter().map(|x| x.ch).collect();
                assert!(!s.contains("  "), "no inter-cell padding captured: {:?}", s);
            }
        }
    }

    #[test]
    fn sgr_styles_and_utf8() {
        let mut t = Transcript::new(daylight());
        t.feed(&session_corpus());
        let out = &t.frozen_blocks()[2];
        let Some(Item::Line(l)) = out.items.get(1) else {
            panic!("the red-error line follows the table");
        };
        let s = line_str(l);
        assert_eq!(s, "red error plain \u{e9}");
        let red_style = out.styles[l.cells[0].style as usize];
        let pal = daylight();
        assert_eq!(
            red_style.fg, pal.ansi[1],
            "SGR 31 resolved against parchment"
        );
        let plain_style = out.styles[l.cells[10].style as usize];
        assert_eq!(plain_style.fg, pal.fg, "SGR 0 reset");
        assert_eq!(l.cells[s.chars().count() - 1].ch, '\u{e9}', "UTF-8 decoded");
    }

    fn pre_of(items: &[Item]) -> &[Line] {
        items
            .iter()
            .find_map(|i| match i {
                Item::Pre(l) => Some(l.as_slice()),
                _ => None,
            })
            .expect("an Item::Pre in the block")
    }

    #[test]
    fn pre_block_captures_verbatim_lines() {
        // PL-1b: a `pre` block builds ONE Item::Pre holding its lines VERBATIM
        // -- internal spacing preserved (no collapse), line breaks significant.
        let mut t = Transcript::new(daylight());
        t.feed(&frames(&[
            F::Open(Op::Pre, &[]),
            F::Text("a  b\n"), // two spaces
            F::Text("cd\n"),
            F::Close(Op::Pre),
        ]));
        let items = &t.open_block().items;
        let lines = pre_of(items);
        assert_eq!(lines.len(), 2, "two verbatim pre lines");
        assert_eq!(line_str(&lines[0]), "a  b", "spacing preserved (no collapse)");
        assert_eq!(line_str(&lines[1]), "cd");
        assert_eq!(items.len(), 1, "the pre content did not leak into Line items");
    }

    #[test]
    fn pre_inline_obj_keeps_its_span() {
        // An inline `obj` inside a pre keeps its span (a path in a `la` listing
        // stays a resolvable object even though the block is mono).
        let mut t = Transcript::new(daylight());
        t.feed(&frames(&[
            F::Open(Op::Pre, &[]),
            F::Text("see "),
            F::Open(Op::Obj, &[("type", "path"), ("ref", "/bin")]),
            F::Text("bin"),
            F::Close(Op::Obj),
            F::Text("\n"),
            F::Close(Op::Pre),
        ]));
        let b = t.open_block();
        let lines = pre_of(&b.items);
        assert_eq!(line_str(&lines[0]), "see bin");
        let st = b.styles[lines[0].cells[4].style as usize]; // the 'b' of "bin"
        assert_ne!(st.obj, 0, "the obj run's cell carries an obj index");
        let obj = &b.objs[(st.obj - 1) as usize];
        assert_eq!((&*obj.ty, &*obj.refv), ("path", "/bin"));
    }

    #[test]
    fn pre_is_bounded_under_a_line_flood() {
        // A hostile `pre` (a newline storm) stays bounded: the accumulator caps
        // at the per-block line limit -- the format-fuzz DoS floor (KT-1).
        let mut t = Transcript::with_caps(daylight(), DEFAULT_MAX_BLOCKS, DEFAULT_MAX_COST, 8);
        let mut parts = vec![F::Open(Op::Pre, &[])];
        for _ in 0..100 {
            parts.push(F::Text("\n"));
        }
        parts.push(F::Close(Op::Pre));
        t.feed(&frames(&parts));
        let lines = pre_of(&t.open_block().items);
        assert!(lines.len() <= 8, "the pre line count is capped: {}", lines.len());
    }

    /// Each item as its text and the episode it carries (a structure item
    /// names itself, with no episode).
    fn episodes_of(items: &[Item]) -> Vec<(String, u32)> {
        items
            .iter()
            .map(|i| match i {
                Item::Line(l) => (line_str(l), l.episode),
                Item::Pre(_) => (String::from("<pre>"), u32::MAX),
                Item::Table(_) => (String::from("<table>"), u32::MAX),
                Item::Rule => (String::from("<rule>"), u32::MAX),
                Item::Image { .. } => (String::from("<image>"), u32::MAX),
            })
            .collect()
    }

    fn owned(v: &[(&str, u32)]) -> Vec<(String, u32)> {
        v.iter().map(|&(s, e)| (String::from(s), e)).collect()
    }

    #[test]
    fn an_aside_s_lines_carry_its_episode() {
        // HALCYON-VISUAL 8.4, byte-fed: an aside gathers nothing -- each line
        // is the block's own and carries the aside's episode, its empty line
        // too (the passage's paragraph break). The line pending at the open
        // is outside it, the one pending at the close inside; two asides are
        // two episodes.
        let mut t = Transcript::new(daylight());
        t.feed(&frames(&[
            F::Open(Op::Zone, &[("k", "output")]),
            F::Text("lead"),
            F::Open(Op::Aside, &[]),
            F::Text("one\n\ntail"),
            F::Close(Op::Aside),
            F::Text("between\n"),
            F::Open(Op::Aside, &[]),
            F::Text("two\n"),
            F::Close(Op::Aside),
            F::Text("after\n"),
        ]));
        let got = episodes_of(&t.open_block().items);
        let (e1, e2) = (got[1].1, got[5].1);
        assert!(e1 != 0 && e2 != 0 && e1 != e2, "{:?}", got);
        let want = [("lead", 0), ("one", e1), ("", e1), ("tail", e1), ("between", 0), ("two", e2), ("after", 0)];
        assert_eq!(got, owned(&want));
        assert!(t.open_block().annotated_own, "an aside annotates its zone");
    }

    #[test]
    fn an_aside_nests_no_block_op() {
        // BEACON 12.1 rule 5: inside an aside a heading, a `pre`, a table, a
        // zone, a rule and a program's own mark are ignored -- no freeze, no
        // structure, every line still the aside's -- while `em` still styles
        // its cells. A nested aside's open is ignored too, so the close after
        // it is the aside's own.
        let mut t = Transcript::new(daylight());
        t.feed(&frames(&[
            F::Open(Op::Zone, &[("k", "output")]),
            F::Open(Op::Aside, &[]),
            F::Open(Op::Hdr, &[("level", "1")]),
            F::Text("h"),
            F::Close(Op::Hdr),
            F::Text("\n"),
            F::Open(Op::Pre, &[]),
            F::Text("p\n"),
            F::Close(Op::Pre),
            F::Open(Op::Table, &[("cols", "l"), ("hdr", "0")]),
            F::Open(Op::Row, &[]),
            F::Open(Op::Cell, &[]),
            F::Text("c"),
            F::Close(Op::Cell),
            F::Close(Op::Row),
            F::Close(Op::Table),
            F::Text("\n"),
            F::Open(Op::Zone, &[("k", "prompt")]),
            F::Text("z\n"),
            F::Close(Op::Zone),
            F::Point(Op::Rule, &[]),
            F::Point(Op::Mark, &[("k", "prog"), ("text", "inner")]),
            F::Open(Op::Em, &[("class", "strong")]),
            F::Text("e"),
            F::Close(Op::Em),
            F::Text("\n"),
            F::Open(Op::Aside, &[]),
            F::Text("n\n"),
            F::Close(Op::Aside),
            F::Text("out\n"),
        ]));
        assert!(t.frozen_blocks().is_empty(), "a zone frame inside the aside froze nothing");
        let b = t.open_block();
        let got = episodes_of(&b.items);
        let e = got[0].1;
        assert_ne!(e, 0);
        let want = [("h", e), ("p", e), ("c", e), ("z", e), ("e", e), ("n", e), ("out", 0)];
        assert_eq!(got, owned(&want));
        let cell = |item: usize| match &b.items[item] {
            Item::Line(l) => b.styles[l.cells[0].style as usize],
            _ => unreachable!(),
        };
        assert_eq!(cell(0).hdr, 0, "the heading inside was ignored");
        assert_eq!(cell(4).em, EM_STRONG, "em styles a cell inside");
        assert_eq!(t.prog, None, "a program's mark inside was ignored");
    }

    #[test]
    fn a_shell_mark_ends_an_open_aside() {
        // A command that dies inside its aside: the shell's `exit` mark ends
        // it -- the pending line kept as the aside's, the mark landing on the
        // block -- and the zone close after it is honoured again. A `cmd`
        // mark ends one the same way.
        let mut t = Transcript::new(daylight());
        t.feed(&frames(&[
            F::Open(Op::Zone, &[("k", "output")]),
            F::Point(Op::Mark, &[("k", "cmd"), ("text", "boxed")]),
            F::Open(Op::Aside, &[]),
            F::Text("cut"),
            F::Point(Op::Mark, &[("k", "exit"), ("code", "1")]),
            F::Close(Op::Zone),
            F::Open(Op::Zone, &[("k", "prompt")]),
            F::Text("p\n"),
            F::Close(Op::Zone),
            F::Open(Op::Zone, &[("k", "output")]),
            F::Open(Op::Aside, &[]),
            F::Text("again"),
            F::Point(Op::Mark, &[("k", "cmd"), ("text", "next")]),
            F::Text("plain\n"),
        ]));
        let frozen = t.frozen_blocks();
        assert_eq!(frozen.len(), 2, "both zone closes froze their blocks");
        let got = episodes_of(&frozen[0].items);
        assert_eq!(got.len(), 1, "{:?}", got);
        assert_eq!(got[0].0, "cut");
        assert_ne!(got[0].1, 0, "the pending line was the aside's");
        assert_eq!(frozen[0].exit, Some(1), "the exit mark landed");
        assert_eq!(episodes_of(&frozen[1].items), owned(&[("p", 0)]));
        let got = episodes_of(&t.open_block().items);
        assert_eq!(got.len(), 2, "{:?}", got);
        assert_ne!(got[0].1, 0, "the pending line was the second aside's");
        assert_eq!(got[1], (String::from("plain"), 0), "the cmd mark ended the aside");
        assert_eq!(t.open_block().cmd.as_deref(), Some("next"));
    }

    #[test]
    fn an_aside_goes_on_across_a_continuation_freeze() {
        // An aside longer than the block's line cap: the continuation freeze
        // cuts the block (no zone frame reaches freeze_open while an aside is
        // open, so this is the one freeze it meets), and the aside goes on in
        // the next block, its lines still carrying the episode, so each block
        // frames its part.
        let mut t = Transcript::with_caps(daylight(), DEFAULT_MAX_BLOCKS, DEFAULT_MAX_COST, 4);
        t.feed(&frames(&[
            F::Open(Op::Zone, &[("k", "output")]),
            F::Open(Op::Aside, &[]),
            F::Text("a\nb\nc\nd\ne\n"),
            F::Close(Op::Aside),
            F::Text("out\n"),
            F::Close(Op::Zone),
        ]));
        let frozen = t.frozen_blocks();
        assert_eq!(frozen.len(), 2, "the cap cut the zone once");
        let e = episodes_of(&frozen[0].items)[0].1;
        assert_ne!(e, 0);
        assert_eq!(episodes_of(&frozen[0].items), owned(&[("a", e), ("b", e), ("c", e), ("d", e)]));
        assert!(frozen[1].continuation);
        assert_eq!(episodes_of(&frozen[1].items), owned(&[("e", e), ("out", 0)]));
    }

    #[test]
    fn the_block_spec_registry_is_bounded() {
        // Cells mode: every `pre` and `aside` a tile's frames open is kept for
        // the episodes of its rebuilt lines, in a registry bounded like the
        // table specs (KT-1): a flood of opens holds MAX_BLOCK_SPECS, the
        // newest. A block whose spec has gone gives its lines UNKNOWN_EPISODE,
        // so its rows still join though an em inside puts a second serial on
        // them, as an obj per row does in `la`'s pre.
        let mut t = Transcript::with_caps(daylight(), 1000, 1 << 20, 10_000);
        t.set_cells_mode(true);
        let mut spans = SpanMap::new();
        let mut serial = 0u32;
        let mut frame = |t: &mut Transcript, spans: &mut SpanMap, bytes: Vec<u8>| -> u32 {
            serial += 1;
            t.feed_frame(&bytes, serial);
            spans.note(serial, t.span_tag());
            serial
        };
        let enc = |open: bool, op: Op| {
            let mut b = Vec::new();
            if open {
                wire::open(&mut b, op, &[]);
            } else {
                wire::close(&mut b, op);
            }
            b
        };
        frame(&mut t, &mut spans, {
            let mut b = Vec::new();
            wire::open(&mut b, Op::Zone, &[("k", "output")]);
            b
        });
        let strong = || {
            let mut b = Vec::new();
            wire::open(&mut b, Op::Em, &[("class", "strong")]);
            b
        };
        let aside_open = frame(&mut t, &mut spans, enc(true, Op::Aside));
        let aside_em = frame(&mut t, &mut spans, strong());
        frame(&mut t, &mut spans, enc(false, Op::Em));
        frame(&mut t, &mut spans, enc(false, Op::Aside));
        let pre_open = frame(&mut t, &mut spans, enc(true, Op::Pre));
        let pre_em = frame(&mut t, &mut spans, strong());
        frame(&mut t, &mut spans, enc(false, Op::Em));
        frame(&mut t, &mut spans, enc(false, Op::Pre));
        for i in 0..1000 {
            let op = if i % 2 == 0 { Op::Pre } else { Op::Aside };
            frame(&mut t, &mut spans, enc(true, op));
            frame(&mut t, &mut spans, enc(false, op));
        }
        assert_eq!(t.block_specs.len(), MAX_BLOCK_SPECS, "the registry is bounded");
        assert!(t.block_specs.iter().all(|s| s.open_serial > pre_em), "the oldest went first");
        let cell = |ch: char, span: u32| vt::Cell {
            ch,
            fg: 0,
            bg: 0,
            attrs: 0,
            span,
        };
        let rows = [
            vec![cell('q', aside_open)],
            vec![cell('r', aside_em)],
            vec![cell('s', pre_open)],
            vec![cell('t', pre_em)],
        ];
        t.push_scrolled_rows(&rows, &[false; 4], &spans);
        let items = &t.open_block().items;
        let unknown = UNKNOWN_EPISODE;
        assert_eq!(
            episodes_of(items),
            owned(&[("q", unknown), ("r", unknown), ("<pre>", u32::MAX)]),
            "gone specs: one episode, so each block's rows join"
        );
        let pre: Vec<String> = pre_of(items).iter().map(line_str).collect();
        assert_eq!(pre, ["s", "t"], "the pre's two rows are one block");
    }

    /// One random block-op stream (a seeded xorshift): zones, asides, pres,
    /// headings, tables with rows and cells, ems, objs, the shell's marks, a
    /// program's mark, rules, text and newlines, in any order and nesting.
    fn random_stream(seed: &mut u64, parts: usize) -> Vec<Vec<u8>> {
        let mut next = || {
            *seed ^= *seed << 13;
            *seed ^= *seed >> 7;
            *seed ^= *seed << 17;
            *seed
        };
        let mut frames = Vec::new();
        for _ in 0..parts {
            let mut b = Vec::new();
            let pick = next() % 22;
            match pick {
                0 => wire::open(&mut b, Op::Zone, &[("k", "output")]),
                1 => wire::close(&mut b, Op::Zone),
                2 | 3 => wire::open(&mut b, Op::Aside, &[]),
                4 | 5 => wire::close(&mut b, Op::Aside),
                6 => wire::open(&mut b, Op::Pre, &[]),
                7 => wire::close(&mut b, Op::Pre),
                8 => wire::open(&mut b, Op::Hdr, &[("level", "2")]),
                9 => wire::close(&mut b, Op::Hdr),
                10 => wire::open(&mut b, Op::Table, &[("cols", "ll")]),
                11 => wire::close(&mut b, Op::Table),
                12 => wire::open(&mut b, if next() % 2 == 0 { Op::Row } else { Op::Cell }, &[]),
                13 => wire::close(&mut b, if next() % 2 == 0 { Op::Row } else { Op::Cell }),
                14 => wire::open(&mut b, Op::Em, &[("class", "strong")]),
                15 => wire::close(&mut b, Op::Em),
                16 => wire::open(&mut b, Op::Obj, &[("type", "path"), ("ref", "/x")]),
                17 => wire::close(&mut b, Op::Obj),
                18 => {
                    let k = ["cmd", "exit", "prog"][(next() % 3) as usize];
                    wire::point(&mut b, Op::Mark, &[("k", k)]);
                }
                19 => wire::point(&mut b, Op::Rule, &[]),
                _ => b.extend_from_slice([&b"w"[..], b"w\n", b"\n"][(next() % 3) as usize]),
            }
            frames.push(b);
        }
        frames
    }

    #[test]
    fn random_streams_keep_each_aside_s_lines_together() {
        // The containment rule as a property, byte-fed: whatever the stream,
        // the lines of one aside are one run -- nothing is gathered into it
        // and nothing splits it, across blocks too (a small line cap forces
        // continuations) -- and no episode is used twice.
        let mut seed = 0x9e37_79b9_7f4a_7c15u64;
        for round in 0..400 {
            let mut t = Transcript::with_caps(daylight(), DEFAULT_MAX_BLOCKS, DEFAULT_MAX_COST, 6);
            for f in random_stream(&mut seed, 120) {
                t.feed(&f);
            }
            let seq: Vec<Option<u32>> = t
                .frozen_blocks()
                .iter()
                .chain(core::iter::once(t.open_block()))
                .flat_map(|b| b.items.iter())
                .map(|i| match i {
                    Item::Line(l) => Some(l.episode),
                    _ => None,
                })
                .collect();
            for (i, e) in seq.iter().enumerate() {
                let Some(e) = *e else { continue };
                if e == 0 {
                    continue;
                }
                let last = seq.iter().rposition(|x| *x == Some(e)).unwrap();
                assert!(
                    seq[i..=last].iter().all(|x| *x == Some(e)),
                    "round {}: aside {} is not one run: {:?}",
                    round,
                    e,
                    &seq[i..=last]
                );
            }
        }
    }

    #[test]
    fn random_frames_keep_the_block_registry_in_step_with_the_held_block() {
        // Cells mode, the same streams one frame each: the last block spec is
        // open exactly while a `pre` or an aside is held, no other spec is
        // ever open (so none can claim a later block's lines), and the
        // registry stays bounded.
        let mut seed = 0x2545_f491_4f6c_dd1du64;
        for round in 0..200 {
            let mut t = Transcript::with_caps(daylight(), 1000, 1 << 20, 10_000);
            t.set_cells_mode(true);
            for (n, f) in random_stream(&mut seed, 200).iter().enumerate() {
                t.feed_frame(f, n as u32 + 1);
                let open = t.block_specs.iter().filter(|s| s.close_serial == u32::MAX).count();
                let back_open = t.block_specs.back().is_some_and(|s| s.close_serial == u32::MAX);
                assert!(open <= 1, "round {} frame {}: {} open specs", round, n, open);
                assert_eq!(back_open, t.held(), "round {} frame {}", round, n);
                assert!(t.block_specs.len() <= MAX_BLOCK_SPECS);
            }
        }
    }

    #[test]
    fn a_block_op_inside_a_heading_is_ignored() {
        // BEACON 12.1: a heading holds inline text only. A `pre` or an `aside`
        // opened inside one is ignored, so the heading's own close still ends
        // it; honoured, the block's guard would swallow that close and the
        // heading would style the rest of the zone.
        for op in [Op::Pre, Op::Aside] {
            let mut t = Transcript::new(daylight());
            t.feed(&frames(&[
                F::Open(Op::Zone, &[("k", "output")]),
                F::Open(Op::Hdr, &[("level", "2")]),
                F::Text("T"),
                F::Open(op, &[]),
                F::Text("x"),
                F::Close(Op::Hdr),
                F::Text("y\n"),
                F::Close(op),
                F::Text("after\n"),
            ]));
            let b = t.open_block();
            assert_eq!(episodes_of(&b.items), owned(&[("Txy", 0), ("after", 0)]), "{:?}", op);
            let hdr = |item: usize, col: usize| match &b.items[item] {
                Item::Line(l) => b.styles[l.cells[col].style as usize].hdr,
                _ => unreachable!(),
            };
            assert_ne!(hdr(0, 1), 0, "x is the heading's ({:?})", op);
            assert_eq!(hdr(0, 2), 0, "the heading's close ended it ({:?})", op);
            assert_eq!(hdr(1, 0), 0, "nothing after it is a heading ({:?})", op);
        }
    }

    #[test]
    fn pre_is_bounded_under_a_byte_flood() {
        // Wide lines are bounded by the byte budget (transient_cap()), not only
        // the line cap. A ~16 MiB pre also charges enough to FREEZE the block
        // on close, so the Item::Pre may land in a frozen block -- look across
        // both. The invariant: fewer lines than fed (bytes dropped some) AND
        // the content stays within one line of the cap.
        let mut t = Transcript::new(daylight());
        let wide: String = core::iter::repeat('x').take(4000).collect();
        let framed: Vec<String> = (0..700).map(|_| format!("{wide}\n")).collect();
        let mut parts = vec![F::Open(Op::Pre, &[])];
        for l in framed.iter() {
            parts.push(F::Text(l.as_str()));
        }
        parts.push(F::Close(Op::Pre));
        t.feed(&frames(&parts));
        let mut lines_len = 0usize;
        let mut cells = 0usize;
        let measure = |ls: &[Line], ll: &mut usize, cc: &mut usize| {
            *ll = ls.len();
            *cc = ls.iter().map(|l| l.cells.len()).sum();
        };
        for b in t.frozen_blocks().iter() {
            for it in b.items.iter() {
                if let Item::Pre(ls) = it {
                    measure(ls, &mut lines_len, &mut cells);
                }
            }
        }
        for it in t.open_block().items.iter() {
            if let Item::Pre(ls) = it {
                measure(ls, &mut lines_len, &mut cells);
            }
        }
        assert!(lines_len > 0, "the pre landed (open or frozen)");
        assert!(
            lines_len < 700,
            "the byte budget dropped lines: {lines_len} of 700 fed"
        );
        assert!(
            cells * 8 <= t.transient_cap() + 4096 * 8,
            "pre content bounded within one line of the cap: {} MiB",
            cells * 8 / (1 << 20)
        );
    }

    #[test]
    fn transient_cap_is_half_the_share_floored_at_one_open_block() {
        // F2: the pre/table transient cap = HALF the tile's scrollback share,
        // so N tiles (each share = SESSION_SCROLLBACK_BUDGET/N) sum to at most
        // SESSION_SCROLLBACK_BUDGET/2 regardless of N -- vs a fixed 16 MiB that
        // N tiles multiply into an OOM.
        let mut t = Transcript::new(daylight());
        // The default 32 MiB single-tile share -> 16 MiB (unchanged behavior).
        assert_eq!(t.transient_cap(), 16 << 20);
        // A 4-tile share (8 MiB) -> 4 MiB; aggregate over 4 tiles = 16 MiB.
        t.set_max_cost(8 << 20);
        assert_eq!(t.transient_cap(), 4 << 20);
        // An artificially tiny share floors at one open block, never 0, so a
        // test's set_max_cost(1) still admits a small transient (the floor never
        // binds for a real tile: N <= MAX_PANES keeps share/2 above it).
        t.set_max_cost(1);
        assert_eq!(t.transient_cap(), OPEN_BLOCK_MAX_COST);
    }

    #[test]
    fn the_pre_transient_scales_with_the_tile_share_not_a_fixed_16_mib() {
        // F2 runtime: a small-share tile caps the pre at its half-share, well
        // below the old fixed 16 MiB. Pre-F2 this tile would accumulate 16 MiB.
        // (max_lines high so the BYTE cap binds first, not the line cap.)
        let mut t = Transcript::with_caps(daylight(), 1000, 4 << 20, 1_000_000);
        assert_eq!(t.transient_cap(), 2 << 20, "half the 4 MiB share");
        let wide: String = core::iter::repeat('x').take(4000).collect();
        let framed: Vec<String> = (0..500).map(|_| format!("{wide}\n")).collect();
        let mut parts = vec![F::Open(Op::Pre, &[])];
        for l in framed.iter() {
            parts.push(F::Text(l.as_str()));
        }
        parts.push(F::Close(Op::Pre));
        t.feed(&frames(&parts));
        let mut cells = 0usize;
        for b in t
            .frozen_blocks()
            .iter()
            .chain(core::iter::once(t.open_block()))
        {
            for it in b.items.iter() {
                if let Item::Pre(ls) = it {
                    cells += ls.iter().map(|l| l.cells.len()).sum::<usize>();
                }
            }
        }
        // Bounded within one wide line of the 2 MiB half-share -- NOT 16 MiB.
        assert!(
            cells * 8 <= (2 << 20) + 4000 * 8,
            "pre bounded by the 2 MiB half-share, not 16 MiB: {} KiB",
            cells * 8 / 1024
        );
        assert!(
            cells * 8 > (2 << 20) / 2,
            "the pre accumulated up to its cap (not dropped early): {} KiB",
            cells * 8 / 1024
        );
    }

    #[test]
    fn pre_ignores_a_malformed_nested_block_and_still_closes() {
        // A block op inside a pre is malformed (pre nests only inline): ignored,
        // the pre keeps accumulating and closes cleanly -- no table leaks, no
        // stuck-open pre. The containment guard.
        let mut t = Transcript::new(daylight());
        t.feed(&frames(&[
            F::Open(Op::Pre, &[]),
            F::Text("x\n"),
            F::Open(Op::Table, &[("cols", "l")]), // malformed -> ignored
            F::Text("y\n"),
            F::Close(Op::Table), // ignored
            F::Close(Op::Pre),
            F::Text("after\n"), // an ordinary Line AFTER the pre
        ]));
        let items = &t.open_block().items;
        let lines = pre_of(items);
        assert_eq!(lines.len(), 2, "both x and y are pre lines (the table was ignored)");
        assert_eq!(line_str(&lines[0]), "x");
        assert_eq!(line_str(&lines[1]), "y");
        assert!(
            items
                .iter()
                .any(|i| matches!(i, Item::Line(l) if line_str(l) == "after")),
            "text after the pre is a normal Line (the pre really closed)"
        );
        assert!(
            !items.iter().any(|i| matches!(i, Item::Table(_))),
            "the malformed nested table did not leak"
        );
    }

    #[test]
    fn pre_lays_mono_with_ground_and_gutter() {
        // PL-1b render: a pre lays MONO (every seg FACE_MONO, even an annotated
        // obj run -- a Line would lay that proportional) and emits its two
        // chrome rects (the code-fence ground + the leading 2px gutter rule).
        let mut t = Transcript::new(daylight());
        t.feed(&frames(&[
            F::Open(Op::Pre, &[]),
            F::Open(Op::Obj, &[("type", "path"), ("ref", "/bin")]),
            F::Text("/bin"),
            F::Close(Op::Obj),
            F::Text("\n"),
            F::Close(Op::Pre),
        ]));
        let b = t.open_block();
        let mut gs = crate::raster::GlyphSource::new_vendored(512);
        let sheet = crate::layout::daylight_sheet(100);
        let lb = crate::layout::layout_block(b, 400, &sheet, &mut gs);
        let segs: Vec<_> = lb.lines.iter().flat_map(|l| l.segs.iter()).collect();
        assert!(!segs.is_empty(), "the pre laid glyphs");
        assert!(
            segs.iter().all(|s| s.face == crate::raster::FACE_MONO),
            "every pre seg is mono (the annotation is overridden)"
        );
        assert!(
            lb.rects.iter().any(|r| r.color == sheet.island_ground),
            "the code-fence ground rect (the island ground, `.hal-out`)"
        );
        assert!(
            lb.rects.iter().any(|r| r.color == sheet.island_rule && r.w == 2),
            "the 2px leading gutter rule"
        );
    }

    #[test]
    fn pre_spanning_a_block_freeze_lays_out_without_panic() {
        // F1 (P0): a `pre` open when its block freezes must be finalized into
        // THAT block -- else its Item::Pre commits to the fresh block (0 styles)
        // carrying the old block's style indices, and layout_block's
        // `b.styles[sid]` panics on the stale index. Reachable from an untrusted
        // tile stream: a ScrollOff, or a tile-split's set_max_cost, between
        // pre-open and pre-close. Pre-fix this panics in layout_block.
        let mut t = Transcript::new(daylight());
        // Content before the pre gives the open block an item + cost to freeze on.
        t.feed(&frames(&[F::Text("before\n")]));
        // Open a pre + a styled line: the pre cell interns a style index into the
        // CURRENT open block; the pre line rides self.pre, not the block items.
        t.feed(&frames(&[
            F::Open(Op::Pre, &[]),
            F::Open(Op::Obj, &[("type", "path"), ("ref", "/bin")]),
            F::Text("/bin"),
            F::Close(Op::Obj),
            F::Text("\n"),
        ]));
        // Freeze the open block WHILE the pre is open (the tile-split trigger);
        // the fresh open block has zero styles.
        t.set_max_cost(1);
        t.feed(&frames(&[F::Close(Op::Pre)]));
        // Lay out every block -- pre-fix one panics on the stale style index.
        let mut gs = crate::raster::GlyphSource::new_vendored(512);
        let sheet = crate::layout::daylight_sheet(100);
        for b in t.frozen_blocks() {
            let _ = crate::layout::layout_block(b, 400, &sheet, &mut gs);
        }
        let _ = crate::layout::layout_block(t.open_block(), 400, &sheet, &mut gs);
        // No panic reached here; the pre was finalized into a block, not lost.
        let has_pre = t
            .frozen_blocks()
            .iter()
            .chain(core::iter::once(t.open_block()))
            .any(|b| b.items.iter().any(|it| matches!(it, Item::Pre(_))));
        assert!(has_pre, "the pre was finalized into a block, not lost");
    }

    #[test]
    fn pre_finalized_at_a_scrolloff_triggered_freeze_lays_out_without_panic() {
        // F1's OTHER trigger (the re-round's F6): a freeze mid-pre driven by a
        // ScrollOff (push_scrolled_rows), not a tile-split (set_max_cost). The
        // set_max_cost test above lowers the cap; here finalize_scroll_pending
        // pushes an Item::Line into the open block and, over the open cap,
        // freezes it WHILE a pre is open -- the identical fix arm, reached from
        // the second of the two uncovered callers. It also interleaves a scroll
        // Line before the finalized Item::Pre in one block. Both the scroll
        // line's and the pre's obj-styled cells interned their indices into THIS
        // block; the fix finalizes the pre into it, so layout_block's
        // b.styles[sid] stays in bounds. Pre-fix: the pre carries to a fresh
        // block and layout panics on the stale index.
        let mut t = Transcript::with_caps(daylight(), 1000, 256, 10_000); // open cap 32
        // A pre with an obj-styled cell: the index interns into the open block;
        // the pre line rides self.pre uncharged, so it never freezes its own
        // block (open.cost stays the obj's few bytes, under the cap).
        t.feed(&frames(&[
            F::Open(Op::Pre, &[]),
            F::Open(Op::Obj, &[("type", "path"), ("ref", "/bin")]),
            F::Text("/bin"),
            F::Close(Op::Obj),
            F::Text("\n"),
        ]));
        // One ScrollOff line lands in the open block and pushes it over the open
        // cap: finalize_scroll_pending -> enforce_block_cap -> freeze_open with
        // pre=Some. This is the caller the set_max_cost test does not exercise.
        t.push_scrolled_rows(&[wrow("a scrolled grid line over the tiny cap")], &[false], &SpanMap::new());
        // Close the pre after the freeze: with the fix it is a no-op (already
        // finalized); pre-fix the still-open pre finalizes into the FRESH block
        // (its stale indices name the frozen block), and layout OOB-panics below.
        t.feed(&frames(&[F::Close(Op::Pre)]));
        // Lay out every block -- pre-fix the pre's stale index panics here.
        let mut gs = crate::raster::GlyphSource::new_vendored(512);
        let sheet = crate::layout::daylight_sheet(100);
        for b in t.frozen_blocks() {
            let _ = crate::layout::layout_block(b, 400, &sheet, &mut gs);
        }
        let _ = crate::layout::layout_block(t.open_block(), 400, &sheet, &mut gs);
        // The scroll-triggered freeze finalized the pre into a block (not lost),
        // alongside the scroll Line that triggered it (the interleave).
        let has_pre = t
            .frozen_blocks()
            .iter()
            .chain(core::iter::once(t.open_block()))
            .any(|b| b.items.iter().any(|it| matches!(it, Item::Pre(_))));
        let has_scroll_line = t
            .frozen_blocks()
            .iter()
            .chain(core::iter::once(t.open_block()))
            .any(|b| b.items.iter().any(|it| matches!(it, Item::Line(_))));
        assert!(has_pre, "the pre was finalized by the scroll-triggered freeze");
        assert!(
            has_scroll_line,
            "the ScrollOff line that triggered the freeze is present"
        );
    }

    #[test]
    fn byte_by_byte_equals_whole() {
        let corpus = session_corpus();
        let mut whole = Transcript::new(daylight());
        whole.feed(&corpus);
        let mut split = Transcript::new(daylight());
        for &b in corpus.iter() {
            split.feed(&[b]);
        }
        assert_eq!(
            structure_fingerprint(&whole),
            structure_fingerprint(&split),
            "chunk boundaries are invisible (the streaming property)"
        );
    }

    #[test]
    fn line_discipline_overwrite_tab_bs_el() {
        let mut t = Transcript::new(daylight());
        t.feed(b"abc\rXY\n");
        t.feed(b"a\tb\n");
        t.feed(b"abcd\x08\x08Z\n");
        t.feed(b"wipe me\x1b[2Kk\n");
        let b = t.open_block();
        let l0 = match &b.items[0] {
            Item::Line(l) => line_str(l),
            _ => panic!(),
        };
        assert_eq!(l0, "XYc", "\\r overwrites in place");
        let l1 = match &b.items[1] {
            Item::Line(l) => line_str(l),
            _ => panic!(),
        };
        assert_eq!(l1, "a       b", "tab to the 8-col stop");
        let l2 = match &b.items[2] {
            Item::Line(l) => line_str(l),
            _ => panic!(),
        };
        assert_eq!(l2, "abZd", "backspace repositions, write overwrites");
        let l3 = match &b.items[3] {
            Item::Line(l) => line_str(l),
            _ => panic!(),
        };
        // EL never moves the cursor (VT semantics): the wipe cleared the
        // line, the cursor stayed at col 7, and `k` landed there.
        assert_eq!(l3, "       k", "EL2 wipes without moving the cursor");
    }

    #[test]
    fn fullscreen_intent_latches() {
        let mut t = Transcript::new(daylight());
        t.feed(b"hello\n");
        assert!(!t.raw_vt_intent);
        t.feed(b"\x1b[?1049h");
        assert!(t.raw_vt_intent, "alt-screen enter is the primary trigger");
        t.raw_vt_intent = false;
        t.feed(b"\x1b[5;10H");
        assert!(t.raw_vt_intent, "CUP is fullscreen intent");
        t.raw_vt_intent = false;
        t.feed(b"\x1b[31mstill styled\x1b[0m\n");
        assert!(!t.raw_vt_intent, "SGR alone never latches");
    }

    #[test]
    fn spans_die_at_block_edge_pen_survives() {
        let mut t = Transcript::new(daylight());
        let mut buf = Vec::new();
        wire::open(&mut buf, Op::Zone, &[("k", "output")]);
        wire::open(&mut buf, Op::Em, &[("class", "strong")]);
        buf.extend_from_slice(b"\x1b[31membolden");
        // The zone closes with the em still open + red still set.
        wire::close(&mut buf, Op::Zone);
        t.feed(&buf);
        t.feed(b"after\n");
        let pal = daylight();
        let open = t.open_block();
        let Item::Line(l) = &open.items[0] else {
            panic!()
        };
        let st = open.styles[l.cells[0].style as usize];
        assert_eq!(st.em, EM_NONE, "the em span died at the boundary");
        assert_eq!(
            st.fg, pal.ansi[1],
            "the SGR pen persisted (terminal semantics)"
        );
    }

    #[test]
    fn budget_evicts_oldest() {
        let mut t = Transcript::with_caps(daylight(), 3, usize::MAX, 100);
        for i in 0..6 {
            let mut buf = Vec::new();
            wire::open(&mut buf, Op::Zone, &[("k", "output")]);
            buf.extend_from_slice(format!("cmd {}\n", i).as_bytes());
            wire::close(&mut buf, Op::Zone);
            t.feed(&buf);
        }
        assert_eq!(t.frozen_blocks().len(), 3);
        let Item::Line(l) = &t.frozen_blocks()[0].items[0] else {
            panic!()
        };
        assert_eq!(line_str(l), "cmd 3", "the oldest blocks evicted");
    }

    #[test]
    fn line_cap_freezes_a_continuation() {
        let mut t = Transcript::with_caps(daylight(), 100, usize::MAX, 4);
        let mut buf = Vec::new();
        wire::open(&mut buf, Op::Zone, &[("k", "output")]);
        for i in 0..6 {
            buf.extend_from_slice(format!("l{}\n", i).as_bytes());
        }
        wire::close(&mut buf, Op::Zone);
        t.feed(&buf);
        let blocks = t.frozen_blocks();
        assert_eq!(blocks.len(), 2, "the cap split the monster block");
        assert_eq!(blocks[0].kind, BlockKind::Output);
        assert_eq!(blocks[1].kind, BlockKind::Output);
        assert!(
            blocks[1].continuation,
            "the second is marked a continuation"
        );
    }

    #[test]
    fn floating_exit_mark_attaches_backward() {
        let mut t = Transcript::new(daylight());
        let mut buf = Vec::new();
        wire::open(&mut buf, Op::Zone, &[("k", "output")]);
        buf.extend_from_slice(b"out\n");
        wire::close(&mut buf, Op::Zone);
        wire::point(&mut buf, Op::Mark, &[("k", "exit"), ("code", "7")]);
        t.feed(&buf);
        assert_eq!(
            t.frozen_blocks()[0].exit,
            Some(7),
            "the pre-deviation-8 floating order still lands"
        );
    }

    /// The mark is the last command's or nobody's: a block that ended without
    /// a trace may stand between it and an older command.
    #[test]
    fn a_floating_exit_mark_passes_over_no_block() {
        for gone in [false, true] {
            let mut t = Transcript::new(daylight());
            let mut buf = Vec::new();
            wire::open(&mut buf, Op::Zone, &[("k", "output")]);
            buf.extend_from_slice(b"out\n");
            wire::close(&mut buf, Op::Zone);
            if gone {
                wire::close(&mut buf, Op::Zone);
            }
            t.feed(&buf);
            let last = t.frozen_blocks().back().expect("premise: the command").id;
            assert_eq!((t.frozen_blocks().len(), t.open_block().id == last + 1), (1, !gone), "premise");
            let mut buf = Vec::new();
            wire::point(&mut buf, Op::Mark, &[("k", "exit"), ("code", "7")]);
            t.feed(&buf);
            assert_eq!(t.frozen_blocks()[0].exit, (!gone).then_some(7));
        }
    }

    #[test]
    fn an_exit_mark_ends_a_stuck_open_pre_and_still_lands() {
        // The chrome-content round's stuck-pre P3: a program that dies
        // between its `pre` open and close leaves the pre open, and the
        // SHELL's exit mark that follows was swallowed by the containment
        // guard -- the tile and the bar kept the PREVIOUS command's state.
        // The mark is the shell's: it ends the pre (finalized as-is) and lands.
        let mut t = Transcript::new(daylight());
        let mut buf = Vec::new();
        wire::open(&mut buf, Op::Zone, &[("k", "output")]);
        wire::point(&mut buf, Op::Mark, &[("k", "cmd"), ("text", "crashy")]);
        wire::open(&mut buf, Op::Pre, &[]);
        buf.extend_from_slice(b"partial\n");
        // No close: the program died here.
        wire::point(&mut buf, Op::Mark, &[("k", "exit"), ("code", "139")]);
        t.feed(&buf);
        assert_eq!(t.take_exit(), Some(139), "the exit mark landed");
        assert_eq!(t.open_block().exit, Some(139), "on the zone it completes");
        let lines = pre_of(&t.open_block().items);
        assert_eq!(line_str(&lines[0]), "partial", "the pre was finalized as-is");
        // The containment guard still refuses a RULE inside an open pre.
        let mut t2 = Transcript::new(daylight());
        let mut b2 = Vec::new();
        wire::open(&mut b2, Op::Pre, &[]);
        b2.extend_from_slice(b"x\n");
        wire::point(&mut b2, Op::Rule, &[]);
        t2.feed(&b2);
        assert!(t2.open_block().items.is_empty(), "the pre is still accumulating; the rule was dropped");
        // Cells mode: the pre's tag state clears and the mark lands the same.
        let mut c = Transcript::new(daylight());
        c.set_cells_mode(true);
        let mut f = Vec::new();
        wire::open(&mut f, Op::Zone, &[("k", "output")]);
        c.feed_frame(&f, 1);
        f.clear();
        wire::open(&mut f, Op::Pre, &[]);
        c.feed_frame(&f, 2);
        f.clear();
        wire::point(&mut f, Op::Mark, &[("k", "exit"), ("code", "1")]);
        c.feed_frame(&f, 3);
        assert_eq!(c.take_exit(), Some(1), "cells mode: the exit mark landed through the stuck pre");
    }

    #[test]
    fn split_frame_and_split_utf8_survive_the_cut() {
        // An OSC 1936 frame + a two-byte char, each split mid-sequence
        // across feeds, must parse exactly as when whole.
        let corpus = session_corpus();
        let mut a = Transcript::new(daylight());
        a.feed(&corpus);
        let mut b = Transcript::new(daylight());
        let mid = corpus.len() / 3;
        let mid2 = 2 * corpus.len() / 3;
        b.feed(&corpus[..mid]);
        b.feed(&corpus[mid..mid2]);
        b.feed(&corpus[mid2..]);
        assert_eq!(structure_fingerprint(&a), structure_fingerprint(&b));
    }

    // --- the format-fuzz bounds (the H-2 audit F1..F5) ---------------------

    #[test]
    fn csi_param_overflow_does_not_panic() {
        // A ~10-digit CSI numeric parameter: `saturating_mul(10)` caps the
        // multiply, but a plain `+ digit` add overflows u32 -> panic under
        // the shipped overflow-checks profile -> the console dies (F1). One
        // untrusted escape sequence; must be absorbed.
        let mut t = Transcript::new(daylight());
        t.feed(b"\x1b[9999999999mX\x1b[0m\n");
        // The huge param is a no-op SGR; the text after it survives (the line
        // is flushed into the still-open block -- no zone boundary froze it).
        let Some(Item::Line(l)) = t.open_block().items.first() else {
            panic!("no line")
        };
        assert_eq!(line_str(l), "X");
    }

    #[test]
    fn unbounded_line_soft_wraps_and_stays_bounded() {
        // An endless no-newline stream must not grow one line unboundedly
        // (F3): the soft-wrap flushes it into MAX_LINE_CELLS-wide lines that
        // the block cap + budget then bound.
        let mut t = Transcript::new(daylight());
        let blob = vec![b'a'; MAX_LINE_CELLS * 4 + 17];
        t.feed(&blob);
        assert!(
            t.pending_line().len() <= MAX_LINE_CELLS + 1,
            "the open line is bounded"
        );
        for b in t.frozen_blocks().iter() {
            for it in b.items.iter() {
                if let Item::Line(l) = it {
                    assert!(
                        l.cells.len() <= MAX_LINE_CELLS + 1,
                        "each flushed line is bounded"
                    );
                }
            }
        }
    }

    // The H-3b round F1 (the H-2 F3 re-prosecution): the budget evicts only
    // FROZEN blocks, so an open block that soft-wraps forever must FREEZE on
    // bytes, not only on its 10 000-line count -- else 320 MiB accrue before
    // eviction can reach any of it. Small caps make the test cheap: the open
    // block must never exceed its byte cap, and the whole transcript must
    // stay within one open-cap of the budget.
    // PL-3: the soft-wrap rejoin. A row helper for these tests: chars -> a row
    // of unstyled vt::Cells (span 0 -> the default tag).
    fn wrow(s: &str) -> Vec<vt::Cell> {
        s.chars()
            .map(|ch| vt::Cell {
                ch,
                fg: 0xFFFFFF,
                bg: 0,
                attrs: 0,
                span: 0,
            })
            .collect()
    }

    #[test]
    fn soft_wrapped_scroll_rows_rejoin_into_one_logical_line() {
        // The grid broke "hello world" at col 5 into "hello"(wrapped) +
        // " worl"(wrapped) + "d"(not). The three ScrollOff rows rejoin into ONE
        // Line -- so the flow layout re-wraps at the space, not mid-word (s5) --
        // not three Lines.
        let mut t = Transcript::with_caps(daylight(), 1000, 1 << 20, 10_000);
        let rows = alloc::vec![wrow("hello"), wrow(" worl"), wrow("d")];
        t.push_scrolled_rows(&rows, &[true, true, false], &SpanMap::new());
        let items = &t.open_block().items;
        assert_eq!(items.len(), 1, "three soft-wrapped rows -> one Line");
        let Item::Line(l) = &items[0] else {
            panic!("a Line")
        };
        let s: String = l.cells.iter().map(|c| c.ch).collect();
        assert_eq!(s, "hello world");
    }

    #[test]
    fn a_line_straddling_the_scrollback_edge_renders_whole_while_the_top_continues() {
        // The operator's screenshot: "This is a live transcript ... prints
        // st" scrolled off the top as a soft-wrapped fragment while "ays an
        // object ..." stayed live on row 0. The fragment is held (not yet a
        // line); with the producer's top flag set, the live render seeds its
        // first line with it, so the line reads whole and row 0's cells sit
        // after the head; with the flag clear the tail is a line of its own.
        let mut t = Transcript::with_caps(daylight(), 1000, 1 << 20, 10_000);
        let head = "This is a live transcript, not a terminal emulator: what a command prints st";
        t.push_scrolled_rows(&[wrow(head)], &[true], &SpanMap::new());
        assert!(t.open_block().items.is_empty(), "the fragment is held, not a line");
        let tail = "ays an object -- a path,";
        let mut grid = wrow(tail);
        grid.extend(wrow("next line"));
        let cols = tail.len();
        let text = |b: &Block, i: usize| match &b.items[i] {
            Item::Line(l) => l.cells.iter().map(|c| c.ch).collect::<String>(),
            _ => panic!("a line"),
        };
        let (b, prov) = t.live_block(&grid, cols, 2, &[false, false], &SpanMap::new(), true);
        assert_eq!(b.items.len(), 2);
        assert_eq!(text(&b, 0), alloc::format!("{head}{tail}"), "head + row 0 = the line");
        assert_eq!(prov[0], (0, usize::MAX, head.len()), "row 0 starts after the head");
        assert_eq!(prov[1], (1, usize::MAX, 0));
        assert!(t.open_block().items.is_empty(), "the live render mutates nothing");
        let (b, prov) = t.live_block(&grid, cols, 2, &[false, false], &SpanMap::new(), false);
        assert_eq!(text(&b, 0), tail, "flag clear: the tail alone");
        assert_eq!(prov[0], (0, usize::MAX, 0));
        // The producer's flag clearing is the consumer's cue to finalize
        // the fragment (tile.rs); flushed, it is a line of its own.
        t.flush_scroll_pending(&SpanMap::new());
        assert_eq!(t.open_block().items.len(), 1);
        let (b, _) = t.live_block(&grid, cols, 2, &[false, false], &SpanMap::new(), true);
        assert_eq!(text(&b, 0), tail, "nothing held: the flag seeds nothing");
    }

    #[test]
    fn a_hard_wrapped_batch_stays_one_line_per_row() {
        // The all-false case (a listing of distinct short lines) is unchanged:
        // one Line per row.
        let mut t = Transcript::with_caps(daylight(), 1000, 1 << 20, 10_000);
        let rows = alloc::vec![wrow("dev"), wrow("dl-symlink")];
        t.push_scrolled_rows(&rows, &[false, false], &SpanMap::new());
        assert_eq!(t.open_block().items.len(), 2, "two rows -> two Lines");
    }

    #[test]
    fn a_row_that_left_the_grid_names_the_line_it_is_part_of() {
        let mut t = Transcript::with_caps(daylight(), 1000, 1 << 20, 10_000);
        t.set_cells_mode(true);
        let mut spans = SpanMap::new();
        let tagged = |s: &str| wrow(s).into_iter().map(|c| vt::Cell { span: 1, ..c }).collect::<Vec<_>>();
        assert_eq!(t.landed(0), None, "nothing has come");
        t.push_scrolled_rows(&[wrow("a"), wrow("b1"), wrow("b2"), wrow("c1")], &[false, true, false, true], &spans);
        let open = t.open_block().id;
        let at = |block, item| Some(LineAt { block, item, row: usize::MAX });
        assert_eq!([t.landed(0), t.landed(1), t.landed(2)], [at(open, 0), at(open, 1), at(open, 1)]);
        assert_eq!((t.landed(3), t.landed(4)), (None, None), "one is half of a line, one has not come");
        // The block keeps its id when a zone ends it, and its lines their place.
        t.feed_frame(b"\x1b]1936;v1;zone;k=output\x1b\\", 1);
        spans.note(1, t.span_tag());
        t.push_scrolled_rows(&[tagged("c2"), tagged("d")], &[false, false], &spans);
        let next = t.open_block().id;
        assert_ne!(next, open, "premise: another block");
        assert_eq!([t.landed(1), t.landed(3), t.landed(4), t.landed(5)], [at(open, 1), at(next, 0), at(next, 0), at(next, 1)]);
        // Half of a line that is forgotten is in no block.
        t.push_scrolled_rows(&[wrow("e1")], &[true], &spans);
        t.forget(&BTreeSet::new());
        assert_eq!(t.landed(6), Some(LineAt::GONE));
        // Older than what is remembered: the oldest line that is.
        for _ in 0..SCROLL_LINES_MAX + 5 {
            t.push_scrolled_rows(&[wrow("x")], &[false], &spans);
        }
        assert_eq!(t.landed(0), at(next, 5));
    }

    #[test]
    fn a_shed_counts_only_the_rows_still_on_their_way() {
        // Two rows arrived and the repaint that shows them gone did not: they
        // are the grid's top rows, here already. A reflow that drops one of
        // them sends nothing on its way; of three more it drops, the one here
        // already is not counted either.
        let mut t = Transcript::with_caps(daylight(), 1000, 1 << 20, 10_000);
        t.push_scrolled_rows(&[wrow("a"), wrow("b")], &[false, false], &SpanMap::new());
        assert_eq!((t.rows_scrolled(), t.rows_left()), (2, 0), "premise: two rows here, none shown gone");
        t.note_grid_shed(1);
        assert_eq!((t.rows_scrolled(), t.rows_left()), (2, 1), "a dropped row that arrived counts once");
        t.note_grid_shed(3);
        assert_eq!((t.rows_scrolled(), t.rows_left()), (4, 4), "two of the three are on their way");
        t.push_scrolled_rows(&[wrow("c"), wrow("d")], &[false, false], &SpanMap::new());
        assert_eq!(t.rows_scrolled(), 4, "and arrive once");
        t.note_grid_moved();
        assert_eq!(t.rows_left(), 4, "a repaint shows nothing more gone");
    }

    #[test]
    fn a_repaint_inside_an_open_re_cut_is_a_change() {
        // Outside a re-cut a repaint that shows no row gone changes nothing;
        // inside one it paints over rows the re-cut holds.
        let mut t = Transcript::with_caps(daylight(), 1000, 1 << 20, 10_000);
        let seq = t.seq;
        t.note_grid_moved();
        assert_eq!(t.seq, seq, "no change");
        t.note_grid_recut();
        let seq = t.seq;
        t.note_grid_moved();
        assert_ne!(t.seq, seq, "inside a re-cut every repaint is a change");
    }

    #[test]
    fn a_pending_soft_wrapped_line_spans_push_calls() {
        // The last row of a batch may soft-wrap (its continuation is still on
        // the live grid); the fragment carries to the next call and rejoins,
        // not finalizes early.
        let mut t = Transcript::with_caps(daylight(), 1000, 1 << 20, 10_000);
        t.push_scrolled_rows(&[wrow("abc")], &[true], &SpanMap::new());
        assert_eq!(
            t.open_block().items.len(),
            0,
            "nothing finalizes while a line is pending"
        );
        t.push_scrolled_rows(&[wrow("def")], &[false], &SpanMap::new());
        let items = &t.open_block().items;
        assert_eq!(items.len(), 1, "the completed line finalizes as one Line");
        let Item::Line(l) = &items[0] else {
            panic!("a Line")
        };
        let s: String = l.cells.iter().map(|c| c.ch).collect();
        assert_eq!(s, "abcdef");
    }

    #[test]
    fn flush_scroll_pending_finalizes_an_in_flight_fragment() {
        // A screen-mode change forces a held fragment out as its own Line.
        let mut t = Transcript::with_caps(daylight(), 1000, 1 << 20, 10_000);
        t.push_scrolled_rows(&[wrow("ab")], &[true], &SpanMap::new());
        assert_eq!(t.open_block().items.len(), 0);
        t.flush_scroll_pending(&SpanMap::new());
        assert_eq!(t.open_block().items.len(), 1, "the fragment flushed");
    }

    #[test]
    fn an_endless_soft_wrap_hard_splits_at_max_line_cells() {
        // A never-ending soft-wrapped line (every row wrapped) must not grow the
        // held fragment unbounded: it hard-splits at MAX_LINE_CELLS.
        let mut t = Transcript::with_caps(daylight(), 1000, 8 << 20, 10_000);
        let wide = wrow(&"a".repeat(256));
        let n = (MAX_LINE_CELLS / 256) + 4;
        let rows = alloc::vec![wide; n];
        let wrapped = alloc::vec![true; n]; // never ends
        t.push_scrolled_rows(&rows, &wrapped, &SpanMap::new());
        assert!(
            !t.open_block().items.is_empty(),
            "the endless line hard-split at least once"
        );
        for it in t.open_block().items.iter() {
            if let Item::Line(l) = it {
                assert!(
                    l.cells.len() <= MAX_LINE_CELLS + 256,
                    "a finalized line stayed bounded, got {}",
                    l.cells.len()
                );
            }
        }
    }

    #[test]
    fn cells_mode_rebuilds_table_rule_and_pre_from_tagged_cells() {
        // KT-1 cells mode: the tile's transcript sees only FRAMES; the text is
        // grid cells tagged with the serial of the frame before them. The
        // structure the frames announced -- a table (its rows and cells), a
        // rule, a pre block -- must come back from the tags on BOTH paths:
        // the live grid (`live_block`) and the scroll-off ingest
        // (`push_scrolled_rows`). Pre-fix the transcript captured a text-less
        // table shell + an orphaned rule (phantom blank rows + a rule at the
        // top of the tile) and the grid laid the table's plain realization as
        // misaligned prose.
        let mut t = Transcript::with_caps(daylight(), 1000, 1 << 20, 10_000);
        t.set_cells_mode(true);
        let mut spans = SpanMap::new();
        let mut serial = 0u32;
        let mut frame = |t: &mut Transcript, spans: &mut SpanMap, bytes: Vec<u8>| -> u32 {
            serial += 1;
            t.feed_frame(&bytes, serial);
            spans.note(serial, t.span_tag());
            serial
        };
        let open = |op: Op, args: &[(&str, &str)]| {
            let mut b = Vec::new();
            wire::open(&mut b, op, args);
            b
        };
        let close = |op: Op| {
            let mut b = Vec::new();
            wire::close(&mut b, op);
            b
        };
        frame(&mut t, &mut spans, open(Op::Zone, &[("k", "output")]));
        let s_table = frame(&mut t, &mut spans, open(Op::Table, &[("cols", "lr"), ("hdr", "0")]));
        frame(&mut t, &mut spans, open(Op::Row, &[]));
        let s_k = frame(&mut t, &mut spans, open(Op::Cell, &[]));
        let s_pad1 = frame(&mut t, &mut spans, close(Op::Cell));
        let s_1 = frame(&mut t, &mut spans, open(Op::Cell, &[]));
        frame(&mut t, &mut spans, close(Op::Cell));
        frame(&mut t, &mut spans, close(Op::Row));
        frame(&mut t, &mut spans, open(Op::Row, &[]));
        let s_l = frame(&mut t, &mut spans, open(Op::Cell, &[]));
        let s_pad2 = frame(&mut t, &mut spans, close(Op::Cell));
        let s_3 = frame(&mut t, &mut spans, open(Op::Cell, &[]));
        frame(&mut t, &mut spans, close(Op::Cell));
        frame(&mut t, &mut spans, close(Op::Row));
        frame(&mut t, &mut spans, close(Op::Table));
        let s_rule = {
            let mut b = Vec::new();
            wire::point(&mut b, Op::Rule, &[]);
            frame(&mut t, &mut spans, b)
        };
        // The "after" line's cells are written here (the tile ends the rule
        // episode on them), before the pre opens.
        t.end_rule();
        let s_pre = frame(&mut t, &mut spans, open(Op::Pre, &[]));
        frame(&mut t, &mut spans, close(Op::Pre));
        assert!(
            t.open_block().items.is_empty(),
            "cells mode captures no text-less shells from the frames alone"
        );
        let gc = |ch: char, span: u32| vt::Cell {
            ch,
            fg: 0,
            bg: 0,
            attrs: 0,
            span,
        };
        let row = |parts: &[(&str, u32)]| -> Vec<vt::Cell> {
            let mut r: Vec<vt::Cell> = Vec::new();
            for (s, sp) in parts {
                r.extend(s.chars().map(|c| gc(c, *sp)));
            }
            while r.len() < 12 {
                r.push(gc(' ', 0)); // the grid's never-written tail
            }
            r
        };
        let rows = alloc::vec![
            row(&[("kernel", s_k), ("  ", s_pad1), ("1", s_1)]),
            row(&[("loom", s_l), ("  ", s_pad2), ("333", s_3)]),
            row(&[("after", s_rule)]),
            row(&[("mono", s_pre)]),
        ];
        let grid: Vec<vt::Cell> = rows.iter().flatten().copied().collect();
        // The live grid.
        let (b, prov) = t.live_block(&grid, 12, 4, &[false, false, false, false], &spans, false);
        assert_eq!(b.items.len(), 4, "table, rule, line, pre");
        let Item::Table(tm) = &b.items[0] else {
            panic!("item 0 is the rebuilt table");
        };
        assert_eq!(tm.cols, b"lr".to_vec());
        assert_eq!(tm.src, s_table, "the table joins on its open serial");
        assert_eq!(tm.rows.len(), 2);
        let text = |cells: &[TCell]| cells.iter().map(|c| c.ch).collect::<String>();
        assert_eq!(text(&tm.rows[0][0]), "kernel");
        assert_eq!(text(&tm.rows[0][1]), "1", "the padding between cells is dropped");
        assert_eq!(text(&tm.rows[1][0]), "loom");
        assert_eq!(text(&tm.rows[1][1]), "333");
        assert!(matches!(b.items[1], Item::Rule), "the rule precedes the first line after it");
        let Item::Line(l) = &b.items[2] else {
            panic!("item 2 is the line after the rule");
        };
        assert_eq!(text(&l.cells), "after", "the unused tail is trimmed");
        assert_eq!(l.class, LineClass::Doc, "a zone with structure is a document");
        let Item::Pre(pl) = &b.items[3] else {
            panic!("item 3 is the pre block");
        };
        assert_eq!(text(&pl[0].cells), "mono");
        assert_eq!(prov[0].0, 0, "row 0 maps to the table item");
        assert_eq!(prov[1].0, 0, "row 1 too (the same table)");
        assert_eq!((prov[0].1, prov[1].1), (0, 1), "each grid row names ITS table row");
        assert_eq!(prov[2].0, 2, "row 2 maps past the rule to its line");
        assert_eq!(prov[2].1, usize::MAX, "a plain line has no row");
        assert_eq!((prov[3].0, prov[3].1), (3, 0), "the pre's first line");
        assert_eq!(tm.starts, alloc::vec![alloc::vec![0, 8], alloc::vec![0, 6]], "each cell's grid start column");
        // The scroll-off path rebuilds the same structure into the open block,
        // one row at a time.
        t.push_scrolled_rows(&rows, &[false, false, false, false], &spans);
        let items = &t.open_block().items;
        assert_eq!(items.len(), 4, "scroll-off: table, rule, line, pre");
        let Item::Table(tm2) = &items[0] else {
            panic!("scroll-off item 0 is the table");
        };
        assert_eq!(tm2.rows.len(), 2, "both rows joined one table");
        assert!(matches!(items[1], Item::Rule));
        assert!(matches!(&items[3], Item::Pre(p) if p.len() == 1));
        // The rule is emitted ONCE per rule frame across both paths' lines.
        t.push_scrolled_rows(&[row(&[("more", s_rule)])], &[false], &spans);
        let n_rules = t.open_block().items.iter().filter(|i| matches!(i, Item::Rule)).count();
        assert_eq!(n_rules, 1, "a second line after the same rule adds no rule");
        // A rule directly followed by an inline OPEN (no cells between): the
        // rule rides that open's tag -- its cells ARE the line after the rule.
        // The episode ends when the tile reports cells written after the
        // rule frame (`end_rule`), not at an op: the close noted BEFORE any
        // cells still carries it, the one noted after does not.
        let s_rule2 = {
            let mut b = Vec::new();
            wire::point(&mut b, Op::Rule, &[]);
            frame(&mut t, &mut spans, b)
        };
        assert_eq!(t.rule_open(), Some(s_rule2));
        let s_dim = frame(&mut t, &mut spans, open(Op::Em, &[("class", "dim")]));
        assert!(spans.get(s_dim).unwrap().em & TAG_RULE != 0, "the open after a rule carries it");
        t.end_rule();
        let s_after = frame(&mut t, &mut spans, close(Op::Em));
        assert!(spans.get(s_after).unwrap().em & TAG_RULE == 0, "cells written end the episode");
        assert_eq!(t.rule_open(), None);
        t.push_scrolled_rows(&[row(&[("lineage", s_dim)])], &[false], &spans);
        let n_rules = t.open_block().items.iter().filter(|i| matches!(i, Item::Rule)).count();
        assert_eq!(n_rules, 2, "the rule before the dim line landed via the open's tag");
        // Audit F3: a rule, a TEXT line (its cells carry the rule serial),
        // then an em OPEN starting the next line -- the text line ended the
        // episode, so the open's tag carries no rule and one frame places
        // ONE rule (pre-fix the open still carried it: two rules).
        let s_rule3 = {
            let mut b = Vec::new();
            wire::point(&mut b, Op::Rule, &[]);
            frame(&mut t, &mut spans, b)
        };
        t.end_rule();
        let s_em3 = frame(&mut t, &mut spans, open(Op::Em, &[("class", "dim")]));
        assert!(spans.get(s_em3).unwrap().em & TAG_RULE == 0);
        t.push_scrolled_rows(&[row(&[("abc", s_rule3)]), row(&[("xyz", s_em3)])], &[false, false], &spans);
        let n_rules = t.open_block().items.iter().filter(|i| matches!(i, Item::Rule)).count();
        assert_eq!(n_rules, 3, "one rule frame, one rule");
        frame(&mut t, &mut spans, close(Op::Em));
        // Audit F8: a rule the frames close over (`rule` then `/zone`) is
        // not lost -- the episode survives the close and the next zone's
        // first line (the prompt) carries it.
        let s_rule4 = {
            let mut b = Vec::new();
            wire::point(&mut b, Op::Rule, &[]);
            frame(&mut t, &mut spans, b)
        };
        frame(&mut t, &mut spans, close(Op::Zone));
        assert_eq!(t.rule_open(), Some(s_rule4), "a close does not end the episode");
        // A prompt zone's cells carry TAG_PROMPT and class as the prompt even
        // though the zone-less block before it was dropped (its id is never
        // reused).
        let s_prompt = frame(&mut t, &mut spans, open(Op::Zone, &[("k", "prompt")]));
        assert!(spans.get(s_prompt).unwrap().em & TAG_RULE != 0, "the trailing rule rides into the next zone");
        assert!(spans.get(s_prompt).unwrap().em & TAG_PROMPT != 0);
        let grid2 = row(&[("~ > ", s_prompt)]);
        let (lb, _) = t.live_block(&grid2, 12, 1, &[false], &spans, false);
        assert!(matches!(lb.items[0], Item::Rule), "the rule precedes the prompt line");
        let Item::Line(pl) = &lb.items[1] else {
            panic!("the prompt line");
        };
        assert_eq!(pl.class, LineClass::Prompt);
    }

    #[test]
    fn cells_mode_rebuilt_body_rows_without_the_header_row_are_not_a_header() {
        // Audit F4: a headed table whose header row scrolled off earlier --
        // the live grid holds only BODY rows. The rebuilt table's header
        // flag comes from the row tag (TAG_ROW_HDR), never from the spec
        // alone, so the first body row is not bolded + ruled as a header.
        let mut t = Transcript::with_caps(daylight(), 1000, 1 << 20, 10_000);
        t.set_cells_mode(true);
        let mut spans = SpanMap::new();
        let mut s = 0u32;
        let mut f = |t: &mut Transcript, spans: &mut SpanMap, bytes: Vec<u8>| -> u32 {
            s += 1;
            t.feed_frame(&bytes, s);
            spans.note(s, t.span_tag());
            s
        };
        let open = |op: Op, args: &[(&str, &str)]| {
            let mut b = Vec::new();
            wire::open(&mut b, op, args);
            b
        };
        let close = |op: Op| {
            let mut b = Vec::new();
            wire::close(&mut b, op);
            b
        };
        f(&mut t, &mut spans, open(Op::Table, &[("cols", "lr"), ("hdr", "1")]));
        f(&mut t, &mut spans, open(Op::Row, &[]));
        let s_h = f(&mut t, &mut spans, open(Op::Cell, &[]));
        f(&mut t, &mut spans, close(Op::Cell));
        f(&mut t, &mut spans, close(Op::Row));
        f(&mut t, &mut spans, open(Op::Row, &[]));
        let s_b = f(&mut t, &mut spans, open(Op::Cell, &[]));
        f(&mut t, &mut spans, close(Op::Cell));
        f(&mut t, &mut spans, close(Op::Row));
        f(&mut t, &mut spans, close(Op::Table));
        assert!(spans.get(s_h).unwrap().em & TAG_ROW_HDR != 0);
        assert!(spans.get(s_b).unwrap().em & TAG_ROW_HDR == 0);
        let gc = |ch: char, span: u32| vt::Cell { ch, fg: 0, bg: 0, attrs: 0, span };
        let body: Vec<vt::Cell> = "body".chars().map(|c| gc(c, s_b)).collect();
        let (b, _) = t.live_block(&body, 4, 1, &[false], &spans, false);
        let Item::Table(tm) = &b.items[0] else {
            panic!("a table")
        };
        assert!(!tm.hdr, "only body rows: no header row");
        // With the header row on the grid the table IS headed.
        let mut both: Vec<vt::Cell> = "hdr ".chars().map(|c| gc(c, s_h)).collect();
        both.extend("body".chars().map(|c| gc(c, s_b)));
        let (b, _) = t.live_block(&both, 4, 2, &[false, false], &spans, false);
        let Item::Table(tm) = &b.items[0] else {
            panic!("a table")
        };
        assert!(tm.hdr, "the header row on the grid heads the table");
        assert_eq!(tm.rows.len(), 2);
    }

    #[test]
    fn a_zone_less_annotated_block_never_lends_its_id_to_the_next_zone() {
        // Audit F5: a zone-less block holding only `em` frames (no obj, no
        // items) is cut at the zone open. Its cells on the grid carry tags
        // naming its id; had the next zone reused that id, its raw lines
        // would inherit the dim line's annotation and class as a document.
        // Since the scale round's F7 such a block is KEPT (annotated, so its
        // rows resolve to ITS class when they scroll off); the id rule is
        // the same either way.
        let mut t = Transcript::with_caps(daylight(), 1000, 1 << 20, 10_000);
        t.set_cells_mode(true);
        let mut spans = SpanMap::new();
        let mut buf = Vec::new();
        wire::open(&mut buf, Op::Em, &[("class", "dim")]);
        t.feed_frame(&buf, 1);
        spans.note(1, t.span_tag());
        let dropped_id = spans.get(1).unwrap().block;
        buf.clear();
        wire::close(&mut buf, Op::Em);
        t.feed_frame(&buf, 2);
        spans.note(2, t.span_tag());
        buf.clear();
        wire::open(&mut buf, Op::Zone, &[("k", "output")]);
        t.feed_frame(&buf, 3);
        spans.note(3, t.span_tag());
        let zone_id = spans.get(3).unwrap().block;
        assert_ne!(zone_id, dropped_id, "the cut block's id is not recycled");
        assert!(
            t.block_by_id(dropped_id).is_some_and(|b| b.class() == LineClass::Doc),
            "the annotated zone-less block is kept, a document in its own right"
        );
        let gc = |ch: char, span: u32| vt::Cell { ch, fg: 0, bg: 0, attrs: 0, span };
        let mut grid: Vec<vt::Cell> = "dim".chars().map(|c| gc(c, 1)).collect();
        grid.push(gc(' ', 0));
        grid.extend("raw!".chars().map(|c| gc(c, 3)));
        let (b, _) = t.live_block(&grid, 4, 2, &[false, false], &spans, false);
        let Item::Line(l0) = &b.items[0] else {
            panic!("the dim line")
        };
        let Item::Line(l1) = &b.items[1] else {
            panic!("the raw line")
        };
        assert_eq!(l0.class, LineClass::Doc, "the annotated zone-less line is a document");
        assert_eq!(l1.class, LineClass::Raw, "the output zone's plain line stays raw");
    }

    #[test]
    fn a_plain_output_zone_after_an_annotated_one_stays_raw_wrapped_or_scrolled() {
        // The compose gate at 200% (HALCYON-SCALE SC-4) found `cat /ctl/cpu`
        // rendered as proportional prose after `ls /lib/halcyon` (objects)
        // and `nora`, where the 1.0 leg -- whose `cat` ran BEFORE any
        // annotated command -- rendered a mono island. The model's answer,
        // pinned: a NEW output zone after an annotated zone is its own
        // block, un-annotated, so its lines are RAW whether they sit whole
        // on the grid, soft-wrapped across grid rows (a 31-column grid at
        // 2.0), or scrolled off into the open block.
        let mut t = Transcript::with_caps(daylight(), 1000, 1 << 20, 10_000);
        t.set_cells_mode(true);
        let mut spans = SpanMap::new();
        let mut serial = 0u32;
        let frame = |t: &mut Transcript, spans: &mut SpanMap, serial: &mut u32, f: &dyn Fn(&mut Vec<u8>)| -> u32 {
            let mut b: Vec<u8> = Vec::new();
            f(&mut b);
            *serial += 1;
            t.feed_frame(&b, *serial);
            spans.note(*serial, t.span_tag());
            *serial
        };
        // The annotated command: an output zone with an object, closed.
        let _ = frame(&mut t, &mut spans, &mut serial, &|b| wire::open(b, Op::Zone, &[("k", "output")]));
        let s_obj = frame(&mut t, &mut spans, &mut serial, &|b| wire::open(b, Op::Obj, &[("type", "path"), ("ref", "/lib/aurora")]));
        let _ = frame(&mut t, &mut spans, &mut serial, &|b| wire::close(b, Op::Obj));
        let _ = frame(&mut t, &mut spans, &mut serial, &|b| wire::close(b, Op::Zone));
        // The next prompt, closed; then the plain command's output zone.
        let s_prompt = frame(&mut t, &mut spans, &mut serial, &|b| wire::open(b, Op::Zone, &[("k", "prompt")]));
        let _ = frame(&mut t, &mut spans, &mut serial, &|b| wire::close(b, Op::Zone));
        let s_out = frame(&mut t, &mut spans, &mut serial, &|b| wire::open(b, Op::Zone, &[("k", "output")]));
        let gc = |ch: char, span: u32| vt::Cell { ch, fg: 0, bg: 0, attrs: 0, span };
        let cols = 31;
        let mut grid: Vec<vt::Cell> = Vec::new();
        let mut wrapped: Vec<bool> = Vec::new();
        let row = |grid: &mut Vec<vt::Cell>, wrapped: &mut Vec<bool>, text: &str, span: u32, wrap: bool| {
            let mut cells: Vec<vt::Cell> = text.chars().map(|c| gc(c, span)).collect();
            cells.resize(cols, gc(' ', 0));
            grid.extend(cells);
            wrapped.push(wrap);
        };
        row(&mut grid, &mut wrapped, "aurora", s_obj, false);
        row(&mut grid, &mut wrapped, "~ > cat /ctl/cpu", s_prompt, false);
        row(&mut grid, &mut wrapped, "cpus: 4", s_out, false);
        row(&mut grid, &mut wrapped, "0 43554126878 1024 73203731 42", s_out, true);
        row(&mut grid, &mut wrapped, "673 64 0x610f0000", s_out, false);
        let rows = wrapped.len();
        let (b, _) = t.live_block(&grid, cols, rows, &wrapped, &spans, false);
        let classes: Vec<LineClass> = b
            .items
            .iter()
            .map(|it| match it {
                Item::Line(l) => l.class,
                _ => LineClass::Doc,
            })
            .collect();
        assert_eq!(classes[0], LineClass::Doc, "the object's line is a document");
        assert_eq!(classes[1], LineClass::Prompt);
        assert_eq!(classes.len(), 4, "the wrapped pair joins into one line: {:?}", classes);
        assert_eq!(classes[2], LineClass::Raw, "the plain zone's short line is raw");
        assert_eq!(classes[3], LineClass::Raw, "the plain zone's soft-wrapped line is raw");
        // Scrolled off: the annotated rows leave the grid into the open block
        // first; the plain zone's rows on the grid are still raw.
        let mut t2 = Transcript::with_caps(daylight(), 1000, 1 << 20, 10_000);
        t2.set_cells_mode(true);
        let mut spans2 = SpanMap::new();
        serial = 0;
        let _ = frame(&mut t2, &mut spans2, &mut serial, &|b| wire::open(b, Op::Zone, &[("k", "output")]));
        let s_obj2 = frame(&mut t2, &mut spans2, &mut serial, &|b| wire::open(b, Op::Obj, &[("type", "path"), ("ref", "/lib/aurora")]));
        let _ = frame(&mut t2, &mut spans2, &mut serial, &|b| wire::close(b, Op::Obj));
        let scrolled: Vec<vt::Cell> = "aurora".chars().map(|c| gc(c, s_obj2)).collect();
        t2.push_scrolled_rows(&[scrolled], &[false], &spans2);
        let _ = frame(&mut t2, &mut spans2, &mut serial, &|b| wire::close(b, Op::Zone));
        let _ = frame(&mut t2, &mut spans2, &mut serial, &|b| wire::open(b, Op::Zone, &[("k", "prompt")]));
        let _ = frame(&mut t2, &mut spans2, &mut serial, &|b| wire::close(b, Op::Zone));
        let s_out2 = frame(&mut t2, &mut spans2, &mut serial, &|b| wire::open(b, Op::Zone, &[("k", "output")]));
        let mut grid2: Vec<vt::Cell> = Vec::new();
        let mut wrapped2: Vec<bool> = Vec::new();
        row(&mut grid2, &mut wrapped2, "cpus: 4", s_out2, false);
        row(&mut grid2, &mut wrapped2, "0 43554126878 1024 73203731 42", s_out2, true);
        row(&mut grid2, &mut wrapped2, "673 64 0x610f0000", s_out2, false);
        let (b2, _) = t2.live_block(&grid2, cols, wrapped2.len(), &wrapped2, &spans2, false);
        for it in b2.items.iter() {
            if let Item::Line(l) = it {
                assert_eq!(l.class, LineClass::Raw, "raw after a scrolled-off annotated zone");
            }
        }
    }

    #[test]
    fn an_older_zones_rows_scrolling_off_do_not_annotate_the_open_plain_zone() {
        // The 2.0 compose gate's finding: on a 17-row grid every row scrolls
        // off within one command, so the previous command's rows (an `ls`
        // with objects) leave the grid WHILE the plain `cat` zone is open.
        // They once landed in the cat block, and a scan of its styles then
        // classed it a DOCUMENT: its own rows, scrolled off after them,
        // rendered as prose instead of the mono island. A row lands with its
        // own zone; where that zone's block is gone (after a clear) and the row
        // must land in the cat's, it keeps ITS zone's class, and the cat's
        // class is decided by the cat's own annotation.
        let mut t = Transcript::with_caps(daylight(), 1000, 1 << 20, 10_000);
        t.set_cells_mode(true);
        let mut spans = SpanMap::new();
        let mut serial = 0u32;
        let frame = |t: &mut Transcript, spans: &mut SpanMap, serial: &mut u32, f: &dyn Fn(&mut Vec<u8>)| -> u32 {
            let mut b: Vec<u8> = Vec::new();
            f(&mut b);
            *serial += 1;
            t.feed_frame(&b, *serial);
            spans.note(*serial, t.span_tag());
            *serial
        };
        let gc = |ch: char, span: u32| vt::Cell { ch, fg: 0, bg: 0, attrs: 0, span };
        // The annotated zone (ls with an object), closed -> frozen.
        let _ = frame(&mut t, &mut spans, &mut serial, &|b| wire::open(b, Op::Zone, &[("k", "output")]));
        let ls = t.open_block().id;
        let s_obj = frame(&mut t, &mut spans, &mut serial, &|b| wire::open(b, Op::Obj, &[("type", "path"), ("ref", "/lib/aurora")]));
        let _ = frame(&mut t, &mut spans, &mut serial, &|b| wire::close(b, Op::Obj));
        let _ = frame(&mut t, &mut spans, &mut serial, &|b| wire::close(b, Op::Zone));
        let _ = frame(&mut t, &mut spans, &mut serial, &|b| wire::open(b, Op::Zone, &[("k", "prompt")]));
        let _ = frame(&mut t, &mut spans, &mut serial, &|b| wire::close(b, Op::Zone));
        // The plain zone opens; NOW the older rows leave the grid, then its own.
        let s_out = frame(&mut t, &mut spans, &mut serial, &|b| wire::open(b, Op::Zone, &[("k", "output")]));
        let ls_row: Vec<vt::Cell> = "aurora".chars().map(|c| gc(c, s_obj)).collect();
        let cat_row: Vec<vt::Cell> = "cpus: 4".chars().map(|c| gc(c, s_out)).collect();
        t.push_scrolled_rows(&[ls_row.clone(), cat_row.clone()], &[false, false], &spans);
        let b = t.block_by_id(ls).unwrap();
        assert_eq!((line_classes(b), b.class(), b.objs.len()), (alloc::vec![LineClass::Inherit], LineClass::Doc, 1));
        let b = t.open_block();
        assert_eq!((line_classes(b), b.class()), (alloc::vec![LineClass::Inherit], LineClass::Raw));
        t.forget(&spans.named());
        t.push_scrolled_rows(&[ls_row, cat_row], &[false, false], &spans);
        let b = t.open_block();
        assert!(!b.annotated(), "a foreign row's object does not annotate the open zone");
        assert_eq!(b.class(), LineClass::Raw, "the plain zone stays raw");
        assert_eq!(line_classes(b), [LineClass::Doc, LineClass::Inherit], "the ls row keeps its zone's class; the cat row inherits (raw)");
        assert!(b.styles.iter().any(|s| s.obj != 0), "the foreign row still renders with its object");
        // The live grid's rows of the plain zone are raw too (the source
        // block's annotation is its own).
        let mut grid: Vec<vt::Cell> = "hwcap: 0x3201fb".chars().map(|c| gc(c, s_out)).collect();
        grid.resize(31, gc(' ', 0));
        let (lb, _) = t.live_block(&grid, 31, 1, &[false], &spans, false);
        let Item::Line(l) = &lb.items[0] else { panic!("the live line") };
        assert_eq!(l.class, LineClass::Raw);
        // And an annotated OWN row still makes the zone a document.
        let s_em = frame(&mut t, &mut spans, &mut serial, &|b| wire::open(b, Op::Em, &[("class", "strong")]));
        let own_row: Vec<vt::Cell> = "bold".chars().map(|c| gc(c, s_em)).collect();
        t.push_scrolled_rows(&[own_row], &[false], &spans);
        assert_eq!(t.open_block().class(), LineClass::Doc, "the zone's own annotation counts");
    }

    #[test]
    fn a_continuation_of_an_annotated_zone_stays_a_document() {
        // The scale round's F7 (route 1): the line cap splits a zone whose
        // annotation is a frame opened in its first half; the continuation
        // used to be minted un-annotated and its plain rows laid as a mono
        // island where the first half laid as a document.
        let mut t = Transcript::with_caps(daylight(), 100, usize::MAX, 4);
        let mut buf = Vec::new();
        wire::open(&mut buf, Op::Zone, &[("k", "output")]);
        wire::open(&mut buf, Op::Em, &[("class", "strong")]);
        buf.extend_from_slice(b"Heading\n");
        wire::close(&mut buf, Op::Em);
        for i in 0..6 {
            buf.extend_from_slice(format!("l{}\n", i).as_bytes());
        }
        wire::close(&mut buf, Op::Zone);
        t.feed(&buf);
        let blocks = t.frozen_blocks();
        assert_eq!(blocks.len(), 2, "the cap split the zone");
        assert!(blocks[1].continuation);
        assert!(blocks[0].annotated(), "the first half holds the emphasis");
        assert!(
            blocks[1].annotated(),
            "the continuation inherits the zone's annotation: its plain rows lay as the same document"
        );
        assert_eq!(blocks[1].class(), LineClass::Doc);
    }

    #[test]
    fn a_scrolled_row_of_an_evicted_zone_lands_raw_not_in_the_next_zones_class() {
        // The scale round's F7 (route 2): a row whose zone the budget has
        // already evicted scrolls off, and the first zone that is left is
        // ANNOTATED. Its owner resolves to no block; it must take the raw
        // default, never that zone's document class (which would render it as
        // prose).
        let mut t = Transcript::with_caps(daylight(), 2, 1 << 20, 10_000);
        t.set_cells_mode(true);
        let mut spans = SpanMap::new();
        let mut serial = 0u32;
        let frame = |t: &mut Transcript, spans: &mut SpanMap, serial: &mut u32, f: &dyn Fn(&mut Vec<u8>)| -> u32 {
            let mut b: Vec<u8> = Vec::new();
            f(&mut b);
            *serial += 1;
            t.feed_frame(&b, *serial);
            spans.note(*serial, t.span_tag());
            *serial
        };
        let gc = |ch: char, span: u32| vt::Cell { ch, fg: 0, bg: 0, attrs: 0, span };
        // Zone A (plain), closed; its text is still on the grid.
        let s_a = frame(&mut t, &mut spans, &mut serial, &|b| wire::open(b, Op::Zone, &[("k", "output")]));
        let a_id = t.open_block().id;
        let _ = frame(&mut t, &mut spans, &mut serial, &|b| wire::close(b, Op::Zone));
        // Two more zones freeze behind it, each annotated by an object of its
        // own: the 2-block cap evicts A.
        for _ in 0..2 {
            let _ = frame(&mut t, &mut spans, &mut serial, &|b| wire::open(b, Op::Zone, &[("k", "output")]));
            let _ = frame(&mut t, &mut spans, &mut serial, &|b| wire::open(b, Op::Obj, &[("type", "path"), ("ref", "/lib/aurora")]));
            let _ = frame(&mut t, &mut spans, &mut serial, &|b| wire::close(b, Op::Obj));
            let _ = frame(&mut t, &mut spans, &mut serial, &|b| wire::close(b, Op::Zone));
        }
        assert!(t.block_by_id(a_id).is_none(), "A is evicted");
        let next = t.frozen_blocks()[0].id;
        assert!(next > a_id && t.frozen_blocks()[0].annotated(), "premise: the zone behind A is a document");
        // A's row leaves the grid now.
        let a_row: Vec<vt::Cell> = "old plain".chars().map(|c| gc(c, s_a)).collect();
        t.push_scrolled_rows(&[a_row], &[false], &spans);
        let b = t.block_by_id(next).unwrap();
        assert_eq!(line_classes(b), [LineClass::Raw], "the orphaned row lands raw, not as the next zone's prose");
        assert!(t.open_block().items.is_empty());
    }

    fn line_classes(b: &Block) -> Vec<LineClass> {
        b.items.iter().map(|it| if let Item::Line(l) = it { l.class } else { panic!("not a line") }).collect()
    }

    #[test]
    fn a_zone_less_annotated_block_is_kept_so_its_scrolled_rows_keep_their_class() {
        // The scale round's F7 (route 2, the other face): a program emits an
        // `em` with no zone around it. The Foreign block is annotated but
        // item-less (its text is on the grid), and used to be DROPPED at the
        // next zone's open -- its rows then scrolled off owner-less. Kept,
        // they resolve to their own block's class.
        let mut t = Transcript::with_caps(daylight(), 1000, 1 << 20, 10_000);
        t.set_cells_mode(true);
        let mut spans = SpanMap::new();
        let mut serial = 0u32;
        let frame = |t: &mut Transcript, spans: &mut SpanMap, serial: &mut u32, f: &dyn Fn(&mut Vec<u8>)| -> u32 {
            let mut b: Vec<u8> = Vec::new();
            f(&mut b);
            *serial += 1;
            t.feed_frame(&b, *serial);
            spans.note(*serial, t.span_tag());
            *serial
        };
        let gc = |ch: char, span: u32| vt::Cell { ch, fg: 0, bg: 0, attrs: 0, span };
        let s_em = frame(&mut t, &mut spans, &mut serial, &|b| wire::open(b, Op::Em, &[("class", "strong")]));
        let f_id = t.open_block().id;
        let _ = frame(&mut t, &mut spans, &mut serial, &|b| wire::close(b, Op::Em));
        // The shell opens a plain zone: the Foreign block freezes.
        let s_out = frame(&mut t, &mut spans, &mut serial, &|b| wire::open(b, Op::Zone, &[("k", "output")]));
        assert!(
            t.block_by_id(f_id).is_some(),
            "an annotated zone-less block is kept in cells mode: its rows on the grid still name it"
        );
        let em_row: Vec<vt::Cell> = "bold".chars().map(|c| gc(c, s_em)).collect();
        let own_row: Vec<vt::Cell> = "cpus: 4".chars().map(|c| gc(c, s_out)).collect();
        t.push_scrolled_rows(&[em_row, own_row], &[false, false], &spans);
        // Each lands with its own block, and has that block's class.
        let f = t.block_by_id(f_id).unwrap();
        assert_eq!((line_classes(f), f.class()), (alloc::vec![LineClass::Inherit], LineClass::Doc));
        let b = t.open_block();
        assert_eq!((line_classes(b), b.class()), (alloc::vec![LineClass::Inherit], LineClass::Raw), "the plain zone stays raw");
    }

    #[test]
    fn cells_mode_title_tag_survives_to_the_laid_herald() {
        // The herald through the TILE path: `hdr class=title` arrives as a
        // frame, its text as tagged cells; the title bit must survive the
        // tag packing and centre the laid line (the screendump round found
        // the title left-aligned after the bit moved to 0x04).
        let mut t = Transcript::with_caps(daylight(), 1000, 1 << 20, 10_000);
        t.set_cells_mode(true);
        let mut spans = SpanMap::new();
        let mut b = Vec::new();
        wire::open(&mut b, Op::Hdr, &[("level", "1"), ("class", "title")]);
        t.feed_frame(&b, 1);
        spans.note(1, t.span_tag());
        assert_eq!(t.span_tag().hdr & HDR_MASK, 1 | HDR_TITLE, "the tag carries level 1 + title");
        let mut c = Vec::new();
        wire::close(&mut c, Op::Hdr);
        t.feed_frame(&c, 2);
        spans.note(2, t.span_tag());
        let mut d = Vec::new();
        wire::open(&mut d, Op::Em, &[("class", "dim")]);
        t.feed_frame(&d, 3);
        spans.note(3, t.span_tag());
        let gc = |ch: char, span: u32| vt::Cell { ch, fg: 0, bg: 0, attrs: 0, span };
        let mut grid: Vec<vt::Cell> = "Title".chars().map(|ch| gc(ch, 1)).collect();
        while grid.len() < 20 {
            grid.push(gc(' ', 0));
        }
        grid.extend("deck".chars().map(|ch| gc(ch, 3)));
        while grid.len() < 40 {
            grid.push(gc(' ', 0));
        }
        let (blk, _) = t.live_block(&grid, 20, 2, &[false, false], &spans, false);
        let Item::Line(l) = &blk.items[0] else {
            panic!("the title line");
        };
        let st = blk.styles[l.cells[0].style as usize];
        assert!(hdr_is_title(st.hdr) && hdr_level(st.hdr) == 1, "hdr byte {:#x}", st.hdr);
        assert_eq!(l.cells.len(), 5, "the unused tail is trimmed");
        let sheet = crate::layout::daylight_sheet(100);
        let mut gs = crate::raster::GlyphSource::new_vendored(512);
        let laid = crate::layout::layout_block(&blk, 600, &sheet, &mut gs);
        let x0 = laid.lines[0].segs[0].x;
        assert!(x0 > sheet.pad_x + 100, "the title is centred (x0 = {x0})");
        let x1 = laid.lines[1].segs[0].x;
        assert!(x1 > sheet.pad_x + 100, "the deck is centred (x1 = {x1})");
    }

    #[test]
    fn live_block_joins_soft_wrapped_grid_rows() {
        // PL-4b: "abc"(wrapped) + "def"(not) on a 3x2 grid -> ONE logical line
        // "abcdef"; the provenance maps grid row 1 to column 3 of line 0, the
        // key the program's caret and a click need.
        let t = Transcript::with_caps(daylight(), 1000, 1 << 20, 10_000);
        let grid = wrow("abcdef");
        let (b, prov) = t.live_block(&grid, 3, 2, &[true, false], &SpanMap::new(), false);
        assert_eq!(b.items.len(), 1, "one logical line");
        let Item::Line(l) = &b.items[0] else {
            panic!("a Line")
        };
        let s: String = l.cells.iter().map(|c| c.ch).collect();
        assert_eq!(s, "abcdef");
        assert_eq!(prov, alloc::vec![(0, usize::MAX, 0), (0, usize::MAX, 3)]);
    }

    #[test]
    fn live_block_unwrapped_rows_are_separate_lines() {
        // Two hard-terminated rows -> two logical lines; provenance keeps them
        // apart (each starts at column 0 of its own line).
        let t = Transcript::with_caps(daylight(), 1000, 1 << 20, 10_000);
        let grid = wrow("abcdef");
        let (b, prov) = t.live_block(&grid, 3, 2, &[false, false], &SpanMap::new(), false);
        assert_eq!(b.items.len(), 2, "two logical lines");
        assert_eq!(prov, alloc::vec![(0, usize::MAX, 0), (1, usize::MAX, 0)]);
    }

    #[test]
    fn a_re_budget_residue_is_bounded_by_the_constant_open_cap() {
        // Round-3 F5: the eviction floor keeps the newest frozen block, sized
        // by the open cap in force when it froze -- at a 32 MiB share that
        // was 4 MiB, and across N re-budgeted tiles it summed to 4 MiB x H(N)
        // over the budget. With a CONSTANT open cap the residue is <= that
        // constant (+ the styles charged at freeze) whatever the old share.
        let share = 32 << 20;
        let mut t = Transcript::with_caps(daylight(), 1000, share, 10_000);
        let row: Vec<vt::Cell> = (0..128)
            .map(|_| vt::Cell {
                ch: 'y',
                fg: 0xFFFFFF,
                bg: 0,
                attrs: 0,
                span: 0,
            })
            .collect();
        let rows: Vec<Vec<vt::Cell>> = alloc::vec![row; 64];
        // several cap-sized continuation blocks
        while t.frozen_blocks().len() < 6 {
            t.push_scrolled_rows(&rows, &alloc::vec![false; rows.len()], &SpanMap::new());
            assert!(t.stored_cost() < share, "the caps make blocks");
        }
        let last = t.frozen_blocks().back().map_or(0, |b| b.cost);
        assert!(
            last <= OPEN_BLOCK_MAX_COST + 128 * 1024 + 64 * 1024,
            "a frozen block is bounded by the constant cap (+ one row + styles), got {last}"
        );
        let small = 1 << 20;
        t.set_max_cost(small);
        assert!(
            t.stored_cost()
                <= small + OPEN_BLOCK_MAX_COST + 128 * 1024 + 64 * 1024 + open_cap(small),
            "residue {} exceeds the new share {} plus the constant cap",
            t.stored_cost(),
            small
        );
    }

    #[test]
    fn set_max_cost_evicts_a_quiet_transcript_at_once() {
        // B2-F2: lowering the share of a tile that receives no more output
        // must shrink its retained set NOW -- nothing else will ever push.
        let big = 1 << 20;
        let mut t = Transcript::with_caps(daylight(), 1000, big, 10_000);
        let row: Vec<vt::Cell> = (0..128)
            .map(|_| vt::Cell {
                ch: 'x',
                fg: 0xFFFFFF,
                bg: 0,
                attrs: 0,
                span: 0,
            })
            .collect();
        let rows: Vec<Vec<vt::Cell>> = alloc::vec![row; 64];
        while t.stored_cost() < big - (big / 8) {
            t.push_scrolled_rows(&rows, &alloc::vec![false; rows.len()], &SpanMap::new());
        }
        let before = t.stored_cost();
        assert!(
            before > big / 2,
            "the fill reached the old share ({before})"
        );
        assert!(
            t.frozen_blocks().len() > 1,
            "several frozen blocks to evict"
        );

        let small = big / 4;
        t.set_max_cost(small);
        // At most the new cap plus one un-evictable block (the loop keeps the
        // newest frozen block) plus the new open cap.
        let slack = t.frozen_blocks().back().map_or(0, |b| b.cost) + open_cap(small);
        assert!(
            t.stored_cost() <= small + slack,
            "stored_cost {} still above the new share {} (+{} slack) after set_max_cost",
            t.stored_cost(),
            small,
            slack
        );
        assert!(t.stored_cost() < before, "the re-budget evicted something");
    }

    #[test]
    fn open_block_freezes_on_bytes_so_the_budget_can_evict_it() {
        // 1 MiB budget -> a 128 KiB open cap (4 soft-wrapped lines per block);
        // 4 MiB of newline-free bytes = 32 blocks' worth, of which the budget
        // retains ~7. Without the byte cap the single open block would hold
        // all 4 MiB (128 lines, far below the 10 000-line cap).
        let max_cost = 1 << 20;
        let mut t = Transcript::with_caps(daylight(), 1000, max_cost, 10_000);
        let open_cap = max_cost / 8;
        let line_bytes = MAX_LINE_CELLS * core::mem::size_of::<TCell>();
        let blob = vec![b'z'; 4 << 20];
        for chunk in blob.chunks(4096) {
            t.feed(chunk);
            assert!(
                t.open_block().cost < open_cap + line_bytes,
                "the open block crossed its byte cap without freezing ({})",
                t.open_block().cost
            );
            assert!(
                t.stored_cost <= max_cost + open_cap + line_bytes,
                "stored_cost {} escaped the budget {}",
                t.stored_cost,
                max_cost
            );
        }
        assert!(
            t.frozen_blocks().len() > 1,
            "the retained set holds several frozen blocks (frozen {} stored_cost {})",
            t.frozen_blocks().len(),
            t.stored_cost
        );
        assert!(
            t.frozen_blocks()
                .iter()
                .all(|b| b.cost <= open_cap + line_bytes),
            "every frozen block is bounded by the open cap"
        );
        assert!(
            t.frozen_blocks().iter().filter(|b| b.continuation).count() >= 1,
            "the byte cap froze the stream as continuation blocks"
        );
    }

    #[test]
    fn the_cmd_mark_charges_the_shared_byte_budget_symmetrically() {
        // F1: `mark k=cmd` bumped the output block's `cost` but NOT
        // `stored_cost`. Eviction does `stored_cost -= dead.cost`, so each
        // evicted cmd-marked block subtracted a charge that was never added,
        // drifting the byte budget toward zero until max_cost stopped
        // enforcing (the sibling obj/cell/table/style comment names exactly
        // this hazard). The invariant every content site upholds:
        // stored_cost == the sum of every live block's cost.
        let mut t = Transcript::new(daylight());
        t.feed(&frames(&[
            F::Open(Op::Zone, &[("k", "prompt")]),
            F::Text("$ "),
            F::Close(Op::Zone),
            F::Open(Op::Zone, &[("k", "output")]),
            F::Point(Op::Mark, &[("k", "cmd"), ("text", "make -j8 all")]),
            F::Text("building\n"),
        ]));
        let live: usize =
            t.frozen_blocks().iter().map(|b| b.cost).sum::<usize>() + t.open_block().cost;
        assert_eq!(
            t.stored_cost, live,
            "stored_cost {} != the sum of live block costs {}: the cmd mark's \
             t.len() must charge stored_cost too (else the byte budget drifts)",
            t.stored_cost, live
        );
        assert_eq!(t.last_command(), Some("make -j8 all"));

        // And the drift is fatal at scale: many cmd-marked blocks under a
        // tight budget must keep stored_cost tracking the retained set (never
        // saturating to zero, which would disable max_cost enforcement).
        let mut u = Transcript::with_caps(daylight(), 1000, 1 << 16, 10_000);
        for i in 0..400 {
            let cmd = format!("command-number-{}-with-some-length-to-charge", i);
            u.feed(&frames(&[
                F::Open(Op::Zone, &[("k", "output")]),
                F::Point(Op::Mark, &[("k", "cmd"), ("text", cmd.as_str())]),
                F::Text("out\n"),
                F::Close(Op::Zone),
            ]));
        }
        let live2: usize =
            u.frozen_blocks().iter().map(|b| b.cost).sum::<usize>() + u.open_block().cost;
        assert_eq!(
            u.stored_cost, live2,
            "after eviction stored_cost {} drifted from the retained cost {}",
            u.stored_cost, live2
        );
    }

    #[test]
    fn balanced_obj_frames_stay_bounded() {
        // open Obj / close Obj repeated grows `open.objs` (close only pops the
        // stack) -- capped at MAX_OBJS_PER_BLOCK, degrading to no-obj (F3),
        // which also keeps the idx+1 encoding inside u16 (P3).
        let mut t = Transcript::new(daylight());
        let mut buf = Vec::new();
        for _ in 0..(MAX_OBJS_PER_BLOCK + 500) {
            wire::open(&mut buf, Op::Obj, &[("type", "path"), ("ref", "/x")]);
            wire::close(&mut buf, Op::Obj);
        }
        t.feed(&buf);
        assert!(t.open_block().objs.len() <= MAX_OBJS_PER_BLOCK);
        let (_, obj_depth) = t.nest_depths();
        assert!(obj_depth <= MAX_SPAN_NEST);
    }

    #[test]
    fn distinct_style_spam_stays_bounded() {
        // A truecolor gradient (2^24 distinct fg) with a distinct style per
        // char grows `open.styles` unboundedly and turns style_idx O(n^2)
        // (F3) -- capped at MAX_STYLES_PER_BLOCK.
        let mut t = Transcript::new(daylight());
        let mut buf = Vec::new();
        for i in 0..(MAX_STYLES_PER_BLOCK + 500) {
            let (r, g, b) = (
                (i & 0xff) as u32,
                ((i >> 8) & 0xff) as u32,
                ((i >> 4) & 0xff) as u32,
            );
            buf.extend_from_slice(format!("\x1b[38;2;{};{};{}mZ", r, g, b).as_bytes());
        }
        t.feed(&buf);
        assert!(t.open_block().styles.len() <= MAX_STYLES_PER_BLOCK);
    }

    #[test]
    fn unbounded_table_rows_stay_bounded() {
        // An unclosed table with endless empty rows grows the Vec-of-Vecs
        // (F3) -- rows cap at MAX_TABLE_ROWS; the realized model proves it.
        let mut t = Transcript::new(daylight());
        let mut buf = Vec::new();
        wire::open(&mut buf, Op::Table, &[("cols", "l"), ("hdr", "0")]);
        for _ in 0..(MAX_TABLE_ROWS + 200) {
            wire::open(&mut buf, Op::Row, &[]);
            wire::open(&mut buf, Op::Cell, &[]);
            buf.extend_from_slice(b"c");
            wire::close(&mut buf, Op::Cell);
            wire::close(&mut buf, Op::Row);
        }
        wire::close(&mut buf, Op::Table);
        wire::open(&mut buf, Op::Zone, &[("k", "prompt")]); // force the table's block to freeze
        t.feed(&buf);
        let mut saw = false;
        for b in t.frozen_blocks().iter() {
            for it in b.items.iter() {
                if let Item::Table(tb) = it {
                    saw = true;
                    assert!(tb.rows.len() <= MAX_TABLE_ROWS + 1, "table rows bounded");
                }
            }
        }
        assert!(saw, "the table realized");
    }

    #[test]
    fn deep_nesting_across_feeds_stays_bounded() {
        // The wire depth cap resets per feed() (F4): unbalanced opens paced
        // across drains would grow the nesting stacks without bound. The
        // transcript-side cap holds regardless of chunking.
        let mut t = Transcript::new(daylight());
        for _ in 0..64 {
            let mut buf = Vec::new();
            for _ in 0..8 {
                wire::open(&mut buf, Op::Em, &[("class", "strong")]);
            }
            t.feed(&buf); // 8 opens per feed, never closed
        }
        let (em_depth, _) = t.nest_depths();
        assert!(
            em_depth <= MAX_SPAN_NEST,
            "em nesting bounded across feeds: {}",
            em_depth
        );
    }

    // --- TC-1b: the user's history chord (HALCYON 14.13) --------------------

    /// A cells-mode transcript fed the way a tile feeds it: every frame noted
    /// in a span ring, rows arriving as they leave the grid.
    struct Tc1b {
        t: Transcript,
        spans: SpanMap,
        serial: u32,
    }

    impl Tc1b {
        fn new() -> Tc1b {
            let mut t = Transcript::with_caps(daylight(), 1000, 1 << 20, 10_000);
            t.set_cells_mode(true);
            Tc1b {
                t,
                spans: SpanMap::new(),
                serial: 0,
            }
        }

        fn frame(&mut self, f: &dyn Fn(&mut Vec<u8>)) -> u32 {
            let mut b = Vec::new();
            f(&mut b);
            self.serial += 1;
            self.t.feed_frame(&b, self.serial);
            self.spans.note(self.serial, self.t.span_tag());
            self.serial
        }

        fn cells(text: &str, span: u32) -> Vec<vt::Cell> {
            text.chars()
                .map(|ch| vt::Cell {
                    ch,
                    fg: 0,
                    bg: 0,
                    attrs: 0,
                    span,
                })
                .collect()
        }

        fn row(&mut self, text: &str, span: u32) {
            self.t
                .push_scrolled_rows(&[Self::cells(text, span)], &[false], &self.spans);
        }

        fn zone(&mut self) -> u32 {
            self.frame(&|b| wire::open(b, Op::Zone, &[("k", "output")]))
        }

        fn close(&mut self) -> u32 {
            self.frame(&|b| wire::close(b, Op::Zone))
        }

        fn path(&mut self, p: &str) -> u32 {
            let s = self.frame(&|b| wire::open(b, Op::Obj, &[("type", "path"), ("ref", p)]));
            self.frame(&|b| wire::close(b, Op::Obj));
            s
        }

        fn texts(b: &Block) -> Vec<String> {
            b.items
                .iter()
                .filter_map(|it| match it {
                    Item::Line(l) => Some(line_str(l)),
                    _ => None,
                })
                .collect()
        }
    }

    #[test]
    fn forget_drops_the_history_and_keeps_the_running_zone() {
        let mut c = Tc1b::new();
        let s_a = c.zone();
        c.row("a1", s_a);
        c.close();
        let s_b = c.zone();
        let open_id = c.t.open_block().id;
        c.row("b1", s_b);
        c.row("b2", s_b);
        assert_eq!(c.t.frozen_blocks().len(), 1, "A is history");
        assert_eq!(Tc1b::texts(c.t.open_block()), ["b1", "b2"]);
        c.t.forget(&BTreeSet::new());
        assert!(c.t.frozen_blocks().is_empty(), "every frozen block is gone");
        assert!(
            c.t.open_block().items.is_empty(),
            "so are the running zone's scrolled-off lines"
        );
        assert_eq!(
            c.t.open_block().id,
            open_id,
            "the running zone keeps its identity"
        );
        // Its next row and its close still land in the same block.
        c.row("b3", s_b);
        c.close();
        let b = c.t.frozen_blocks().back().expect("the zone froze");
        assert_eq!(b.id, open_id);
        assert_eq!(Tc1b::texts(b), ["b3"]);
    }

    #[test]
    fn forget_keeps_the_running_zones_class() {
        // Any structure makes a zone a document; the forget takes the
        // structure, never the zone's class.
        let mut t = Transcript::new(daylight());
        t.feed(&frames(&[
            F::Open(Op::Zone, &[("k", "output")]),
            F::Point(Op::Rule, &[]),
            F::Text("under the rule\n"),
        ]));
        assert_eq!(
            t.open_block().class(),
            LineClass::Doc,
            "premise: the rule makes it a document"
        );
        t.forget(&BTreeSet::new());
        assert!(t.open_block().items.is_empty());
        assert_eq!(t.open_block().class(), LineClass::Doc, "still a document");
    }

    #[test]
    fn forget_drops_the_scrolled_off_half_of_a_wrapped_line() {
        let mut c = Tc1b::new();
        let s = c.zone();
        c.t.push_scrolled_rows(&[Tc1b::cells("hello ", s)], &[true], &c.spans);
        assert!(
            c.t.open_block().items.is_empty(),
            "held: the line continues on the grid"
        );
        c.t.forget(&BTreeSet::new());
        c.row("world", s);
        assert_eq!(
            Tc1b::texts(c.t.open_block()),
            ["world"],
            "the forgotten half never rejoins"
        );
    }

    #[test]
    fn forget_keeps_a_husk_of_a_block_the_live_screen_names() {
        let mut c = Tc1b::new();
        c.zone();
        let a = c.t.open_block().id;
        let s_path = c.path("/lib/aurora");
        assert!(c.t.open_block().annotated(), "A's own object annotates it");
        c.close();
        c.zone();
        let b_id = c.t.open_block().id;
        // A's path is still on the screen: the ring names (A, 1).
        c.t.forget(&c.spans.named());
        assert!(c.t.frozen_blocks().is_empty(), "a husk is not history");
        assert_eq!(
            c.t.obj_in_block(a, 1),
            Some(("path", "/lib/aurora")),
            "the path on screen still resolves"
        );
        let h = c.t.block_by_id(a).expect("the husk");
        assert!(h.items.is_empty() && h.styles.is_empty(), "no text");
        assert_eq!(h.class(), LineClass::Doc, "A's class, latched");
        // The path's row leaves the grid now: it brings its object and keeps
        // A's class -- never the raw default, never B's.
        c.row("/lib/aurora", s_path);
        let o = c.t.open_block();
        assert_eq!(o.id, b_id);
        let Some(Item::Line(l)) = o.items.last() else {
            panic!("the row landed in B")
        };
        assert_eq!(l.class, LineClass::Doc);
        let obj = o.styles[l.cells[0].style as usize].obj;
        assert_ne!(obj, 0, "its object came along");
        assert_eq!(&*o.objs[obj as usize - 1].refv, "/lib/aurora");
    }

    #[test]
    fn forget_keeps_nothing_of_a_block_no_live_cell_names() {
        let mut c = Tc1b::new();
        c.zone();
        let a = c.t.open_block().id;
        c.path("/tmp/a");
        c.close();
        c.zone();
        // Every cell A's frames stamped has left the ring.
        let mut named = c.spans.named();
        named.retain(|&(b, _)| b != a);
        c.t.forget(&named);
        assert!(c.t.block_by_id(a).is_none(), "no husk");
        assert_eq!(c.t.obj_in_block(a, 1), None);
    }

    #[test]
    fn a_husk_keeps_only_the_objects_the_screen_names() {
        let mut c = Tc1b::new();
        c.zone();
        let a = c.t.open_block().id;
        for p in ["/one", "/two", "/three"] {
            c.path(p);
        }
        c.close();
        c.zone();
        let named: BTreeSet<(u64, u16)> = [(a, 2)].into_iter().collect();
        c.t.forget(&named);
        assert_eq!(c.t.obj_in_block(a, 2), Some(("path", "/two")));
        assert_eq!(
            c.t.obj_in_block(a, 1),
            None,
            "an unnamed slot resolves to nothing"
        );
        assert_eq!(
            c.t.obj_in_block(a, 3),
            None,
            "nor does one past the last named"
        );
        let h = c.t.block_by_id(a).unwrap();
        assert_eq!(
            h.cost,
            HUSK_OVERHEAD + core::mem::size_of::<(u16, Obj)>() + 2 * HEAP_BLOCK + "path".len() + "/two".len(),
            "a husk costs its block and its named objects"
        );
    }

    #[test]
    fn a_husk_naming_no_object_still_costs_its_block() {
        // The ring can name a block for its class alone. Such a husk holds
        // no text, but it is still a block, and a budget that did not see it
        // would bound nothing.
        let mut c = Tc1b::new();
        let mut ids = Vec::new();
        for text in ["a", "b", "c"] {
            let s = c.zone();
            ids.push(c.t.open_block().id);
            c.row(text, s);
        }
        c.zone();
        c.t.forget(&c.spans.named());
        for &id in ids.iter() {
            assert!(
                c.t.block_by_id(id).is_some(),
                "a husk for each zone the ring names, for its class alone"
            );
        }
        assert!(
            c.t.stored_cost >= ids.len() * core::mem::size_of::<Block>(),
            "each husk charges at least its block: {}",
            c.t.stored_cost
        );
        let cost = c.t.stored_cost;
        c.t.set_max_cost(cost - 1);
        assert!(c.t.block_by_id(ids[0]).is_none(), "the oldest husk went");
        assert!(
            c.t.block_by_id(ids[1]).is_some() && c.t.block_by_id(ids[2]).is_some(),
            "one husk freed enough"
        );
    }

    #[test]
    fn the_budget_evicts_husks_before_any_history() {
        let mut c = Tc1b::new();
        c.zone();
        let a = c.t.open_block().id;
        c.path("/lib/aurora");
        c.close();
        c.zone();
        c.t.forget(&c.spans.named());
        assert!(c.t.block_by_id(a).is_some(), "the husk");
        for text in ["x1", "x2"] {
            let s = c.zone();
            c.row(text, s);
            c.close();
        }
        let hist = c.t.frozen_blocks().len();
        assert!(hist >= 2, "history after the forget: {}", hist);
        // One byte over: one thing must go, and it is the husk.
        let cost = c.t.stored_cost;
        c.t.set_max_cost(cost - 1);
        assert!(c.t.block_by_id(a).is_none(), "the husk went first");
        assert_eq!(c.t.frozen_blocks().len(), hist, "and no history with it");
    }

    #[test]
    fn a_forget_leaves_stored_cost_the_sum_of_what_remains() {
        // The invariant every content site upholds -- stored_cost == every
        // live block's cost -- now counting the husks, and the open block's
        // retained tables (its objects and its cmd mark) once its items go.
        let live = |t: &Transcript| {
            t.frozen_blocks().iter().map(|b| b.cost).sum::<usize>()
                + t.open_block().cost
                + t.husks.iter().map(|h| h.block.cost).sum::<usize>()
        };
        let mut t = Transcript::new(daylight());
        t.feed(&frames(&[
            F::Open(Op::Zone, &[("k", "prompt")]),
            F::Text("$ "),
            F::Close(Op::Zone),
            F::Open(Op::Zone, &[("k", "output")]),
            F::Point(Op::Mark, &[("k", "cmd"), ("text", "make -j8 all")]),
            F::Open(Op::Obj, &[("type", "path"), ("ref", "/src/main.rs")]),
            F::Text("main.rs"),
            F::Close(Op::Obj),
            F::Text(" built\n"),
        ]));
        assert!(!t.frozen_blocks().is_empty() && !t.open_block().items.is_empty());
        t.forget(&BTreeSet::new());
        assert_eq!(
            t.open_block().cost,
            "make -j8 all".len() + OBJ_OVERHEAD,
            "exactly the retained charges: the command, and the slot of an object only a forgotten line used"
        );
        assert_eq!(t.stored_cost, live(&t));
        assert!(t.running(), "the command still runs: its mark stays");
        t.feed(&frames(&[
            F::Text("more\n"),
            F::Close(Op::Zone),
            F::Open(Op::Zone, &[("k", "prompt")]),
            F::Text("$ "),
            F::Close(Op::Zone),
        ]));
        assert_eq!(t.stored_cost, live(&t));
        t.set_max_cost(1);
        assert_eq!(
            t.stored_cost,
            live(&t),
            "eviction subtracts exactly what was charged"
        );
    }

    /// What an ended block still takes: a row that leaves the screen late and makes
    /// the zone a document, and an exit. One copy is made for a reader, of that
    /// block, and what the reader has does not change; without a reader, none.
    #[test]
    fn a_reader_of_ended_blocks_keeps_what_it_had() {
        for held in [false, true] {
            let mut c = Tc1b::new();
            for text in ["a", "b"] {
                let z = c.zone();
                c.row(text, z);
                c.close();
            }
            let z = c.zone();
            let em = c.frame(&|b| wire::open(b, Op::Em, &[("class", "strong")]));
            c.frame(&|b| wire::close(b, Op::Em));
            c.row("c", z);
            c.close();
            let told = |b: &Block| (b.rev, b.late, b.exit, b.class(), Tc1b::texts(b));
            let at: Vec<*const Block> = c.t.frozen_blocks().iter().map(|b| b as *const Block).collect();
            let still = held.then(|| c.t.still());
            let reader = || still.iter().flat_map(|s| s.frozen_blocks());
            let before: Vec<_> = reader().map(told).collect();
            c.row("late", em);
            c.frame(&|b| wire::point(b, Op::Mark, &[("k", "exit"), ("code", "3")]));
            let now = c.t.frozen_blocks();
            let (_, late, exit, class, texts) = told(&now[2]);
            assert_eq!((late, exit, class), (1, Some(3), LineClass::Doc), "premise");
            assert_eq!(texts, ["c", "late"], "premise");
            assert!(reader().map(told).eq(before), "the reader's blocks are what they were");
            let same: Vec<bool> = now.iter().zip(&at).map(|(b, at)| core::ptr::eq(b, *at)).collect();
            assert_eq!(same, [true, true, !held], "held: {held}");
            if let Some(s) = still {
                let its = &s.frozen_blocks()[2];
                let own = its.marks_bytes() + its.lists_bytes(|_| true);
                assert_eq!((c.t.theirs(), s.left_alone_with()), (own, own), "the changed one is the reader's to pay for");
                c.t.nobody_reads();
                assert_eq!(c.t.theirs(), 0);
            }
        }
    }

    /// An exit that comes late, and a frame that makes a zone a document, change no list of
    /// a block: a reader keeps the marks, and the text is of both. A row takes a copy of
    /// that, and goes on to the next block without the memory for one.
    #[test]
    fn a_mark_copies_no_text_and_a_row_asks_before_it_does() {
        for room in [true, false] {
            let mut c = Tc1b::new();
            let z = c.zone();
            let em = c.frame(&|b| wire::open(b, Op::Em, &[("class", "strong")]));
            c.frame(&|b| wire::close(b, Op::Em));
            c.row("c", z);
            c.close();
            let still = c.t.still();
            let texts = |a: &Transcript, b: &Transcript| Rc::ptr_eq(&a.frozen_blocks()[0].items, &b.frozen_blocks()[0].items);
            c.frame(&|b| wire::point(b, Op::Mark, &[("k", "exit"), ("code", "3")]));
            assert_eq!((c.t.frozen_blocks()[0].exit, still.frozen_blocks()[0].exit), (Some(3), None), "premise");
            assert!(texts(&c.t, &still), "one text");
            assert_eq!(c.t.theirs(), still.frozen_blocks()[0].marks_bytes());
            if room {
                c.row("late", em);
            } else {
                crate::short::without_spare(|| c.row("late", em));
            }
            let (there, open) = (Tc1b::texts(&c.t.frozen_blocks()[0]), Tc1b::texts(c.t.open_block()));
            let want: (&[&str], &[&str]) = if room { (&["c", "late"], &[]) } else { (&["c"], &["late"]) };
            assert_eq!((there.as_slice(), open.as_slice()).0, want.0, "room: {room}");
            assert_eq!(open, want.1, "room: {room}");
            assert_eq!(texts(&c.t, &still), !room);
            assert_eq!(Tc1b::texts(&still.frozen_blocks()[0]), ["c"], "the reader has what there was");
            assert_eq!(c.t.theirs(), still.left_alone_with());
            if !room {
                assert_eq!(line_classes(c.t.open_block()), [LineClass::Doc], "with its own zone's class");
            }
        }
    }

    /// Else the bytes that were asked for are somebody else's before the copy has them.
    #[test]
    fn a_row_takes_its_copy_while_the_room_for_it_is_held() {
        let make = || {
            let mut c = Tc1b::new();
            let z = c.zone();
            let em = c.frame(&|b| wire::open(b, Op::Em, &[("class", "strong")]));
            c.frame(&|b| wire::close(b, Op::Em));
            for i in 0..200 {
                c.row(&alloc::format!("row {i}"), z);
            }
            c.close();
            let still = c.t.still();
            (c, still, em)
        };
        let (mut c, _still, _) = make();
        let copy = crate::short::bare(|| _ = c.t.block_for_a_row(0)).1;
        let (mut c, still, em) = make();
        let ((), bare) = crate::short::bare(|| c.row("late", em));
        assert_eq!((c.t.frozen_blocks()[0].late, still.frozen_blocks()[0].late), (1, 0), "premise");
        assert!(copy > 200 && bare < copy / 4, "a copy is {copy} blocks, and {bare} came without room");
        // It asks for that beyond all that is there, a reader's part too.
        let (mut c, _still, em) = make();
        let parts = crate::aside::Parts { frame: 1 << 20, reader: 1 << 20 };
        crate::aside::ballast_is(parts);
        let bytes = c.t.frozen.to_copy(0);
        c.row("late", em);
        assert_eq!(crate::short::laid(), (bytes, parts.whole()));
    }

    /// A program can erase its screen as often as it likes. Under a view that reads no block
    /// and asks for no memory, and a badge finds its place without any.
    #[test]
    fn an_erase_under_a_view_reads_no_block() {
        let mut c = Tc1b::new();
        let z = c.zone();
        for i in 0..200 {
            c.row(&alloc::format!("row {i}"), z);
        }
        c.close();
        let still = c.t.still();
        assert!(c.t.frozen.to_copy(0) > 8192, "premise");
        let ((), most, _) = crate::short::peak(|| c.t.note_screen_erased());
        assert!(most < 1024, "{most}");
        c.t.loose.push_back((c.t.frozen_blocks()[0].id, 1));
        crate::short::without_spare(|| c.t.note_screen_erased());
        assert_eq!((c.t.frozen_blocks()[0].badges.len(), c.t.open_block().badges.len()), (1, 0));
        assert_eq!(c.t.theirs(), still.left_alone_with());
    }

    /// A block that goes takes along what a still copy had of it alone: the budget lets go
    /// of no more than that makes necessary.
    #[test]
    fn what_goes_from_the_history_goes_from_the_account_with_its_copy() {
        let mut c = Tc1b::new();
        let mut last = 0;
        for i in 0..8 {
            last = c.zone();
            c.row(&alloc::format!("row {i} {}", "x".repeat(300)), last);
            c.close();
        }
        let mut still = c.t.still();
        c.t.set_max_cost(usize::MAX);
        c.t.set_held_beside(1);
        for i in 0..8 {
            c.t.block_for_a_row(i).rev += 1;
        }
        let (stored, theirs) = (c.t.stored_cost(), c.t.theirs());
        assert!(theirs > stored / 2 && theirs == still.left_alone_with(), "premise: {theirs} of {stored}, zone {last}");
        c.t.set_max_cost((stored + theirs) / 2);
        still.drop_to(c.t.blocks_dropped());
        assert!((4..=5).contains(&c.t.blocks_dropped()), "{} of 8 gone for half of the bytes", c.t.blocks_dropped());
        assert_eq!(c.t.theirs(), still.left_alone_with());
    }

    /// A theme change reaches both, and copies nothing that they share; what has
    /// gone from the history goes from its still copy when that is told so.
    #[test]
    fn a_still_copy_takes_a_theme_and_an_eviction_with_its_history() {
        let row = |c: &mut Tc1b, text: &str, span: u32| {
            let (fg, bg) = (c.t.pal.fg, c.t.pal.bg);
            let cells = Tc1b::cells(text, span).into_iter().map(|x| vt::Cell { fg, bg, ..x }).collect();
            c.t.push_scrolled_rows(&[cells], &[false], &c.spans);
        };
        let mut c = Tc1b::new();
        let mut late = 0;
        for text in ["a", "b", "c"] {
            let z = c.zone();
            late = c.frame(&|b| wire::open(b, Op::Em, &[("class", "strong")]));
            c.frame(&|b| wire::close(b, Op::Em));
            row(&mut c, text, z);
            c.close();
        }
        let mut still = c.t.still();
        row(&mut c, "late", late);
        let (old, new) = (c.t.pal, Palette { fg: 0xff01_0203, bg: 0xff04_0506, ..c.t.pal });
        let fg = |b: &Block| b.styles[0].fg;
        assert!(c.t.frozen_blocks().iter().all(|b| fg(b) == old.fg), "premise");
        let shared = |t: &Transcript, s: &Transcript| -> Vec<bool> {
            t.frozen_blocks().iter().zip(s.frozen_blocks()).map(|(a, b)| core::ptr::eq(a, b)).collect()
        };
        let before = shared(&c.t, &still);
        assert_eq!(before, [true, true, false], "premise: one has changed");
        let at: Vec<*const Block> = c.t.frozen_blocks().iter().map(|b| b as *const Block).collect();
        c.t.remap_palette_with(&mut still, old, new);
        assert_eq!(shared(&c.t, &still), before, "what was shared is");
        for t in [&c.t, &still] {
            assert!(t.frozen_blocks().iter().all(|b| fg(b) == new.fg), "both changed");
        }
        assert!(c.t.frozen_blocks().iter().zip(at).all(|(b, at)| core::ptr::eq(b, at)), "in place");

        let gone = Rc::downgrade(&c.t.frozen.list[0].block);
        c.t.set_max_cost(c.t.stored_cost() - 1);
        assert_eq!((c.t.blocks_dropped(), still.blocks_dropped()), (1, 0), "premise");
        assert!(gone.upgrade().is_some(), "the copy still has it");
        still.drop_to(c.t.blocks_dropped());
        assert!(gone.upgrade().is_none(), "nobody has it now");
        assert_eq!((still.blocks_dropped(), still.rows_dropped()), (1, 1));
        still.drop_to(u64::MAX);
        assert!(still.frozen_blocks().is_empty(), "and no more than there is");
    }

    /// A theme takes no memory for the blocks that a still copy has too, nor for the lists
    /// of those that have changed beside them since: a history has a thousand.
    #[test]
    fn a_theme_takes_no_memory_for_what_two_have() {
        let mut c = Tc1b::new();
        for i in 0..200 {
            let z = c.zone();
            c.row(&alloc::format!("row {i}"), z);
            c.close();
        }
        let mut still = c.t.still();
        for at in 0..100 {
            c.t.block_at_mut(at).rev += 1;
        }
        let (old, new) = (c.t.pal, Palette { fg: 0xff01_0203, ..c.t.pal });
        let ((), most, held) = crate::short::peak(|| c.t.remap_palette_with(&mut still, old, new));
        assert!(most < 4096 && held == 0, "{most} at most, {held} for good");
        assert_eq!(c.t.theirs(), still.left_alone_with());
    }

    /// `n` commands with a line of `cells` letters each.
    fn commands(c: &mut Tc1b, n: usize, cells: usize) {
        for _ in 0..n {
            let z = c.zone();
            c.row(&"x".repeat(cells), z);
            c.close();
        }
    }

    /// There was memory for what a reader holds, and for what late rows leave to them: a history
    /// that stands still has all that it had. Its share is for both.
    #[test]
    fn a_history_that_stands_still_does_not_pay_for_a_reader() {
        let mut c = Tc1b::new();
        commands(&mut c, 40, 300);
        let _still = c.t.still();
        let stored = c.t.stored_cost();
        assert!(stored > STILL_MIN_COST, "premise: {stored}");
        c.t.stand_still(true);
        c.t.set_held_beside(stored);
        for i in 0..40 {
            c.t.block_for_a_row(i).rev += 1;
        }
        c.t.enforce_budget();
        assert!(c.t.theirs() > stored / 2, "premise");
        assert_eq!((c.t.blocks_dropped(), c.t.stored_cost(), c.t.max_cost()), (0, stored, stored));
        commands(&mut c, 3, 300);
        assert_eq!((c.t.blocks_dropped(), c.t.stored_cost()), (3, stored), "what comes takes the place of the oldest");
        c.t.set_max_cost(c.t.counted() - 1);
        assert_eq!(c.t.blocks_dropped(), 4, "the share");
        c.t.stand_still(false);
        assert!(c.t.max_cost() > stored);
    }

    /// What has gone from it is somebody else's memory by then.
    #[test]
    fn a_history_that_stands_still_does_not_grow_back() {
        for forget in [true, false] {
            let mut c = Tc1b::new();
            let share = c.t.max_cost();
            commands(&mut c, 150, 300);
            let stored = c.t.stored_cost();
            c.t.stand_still(true);
            c.t.set_max_cost(share - 1);
            assert_eq!((c.t.blocks_dropped(), c.t.max_cost()), (0, stored), "a share that is large enough");
            if forget {
                c.t.forget(&BTreeSet::new());
            } else {
                c.t.set_max_cost(stored / 2);
            }
            let left = c.t.stored_cost().max(STILL_MIN_COST);
            c.t.set_max_cost(share);
            assert!(left <= stored / 2 && c.t.max_cost() == left, "{left} of {stored}, and {}", c.t.max_cost());
            commands(&mut c, 300, 300);
            assert!(c.t.stored_cost() <= left, "{} of {left}", c.t.stored_cost());
        }
    }

    /// The block that is open when it begins can be larger than those of a history of its size are.
    #[test]
    fn only_the_first_block_of_a_history_that_stands_still_is_past_its_cap() {
        let mut c = Tc1b::new();
        let z = c.zone();
        for _ in 0..80 {
            c.row(&"x".repeat(100), z);
        }
        let stored = c.t.stored_cost();
        assert!(stored > STILL_MIN_COST && stored == c.t.open_block().cost, "premise: one block of {stored}");
        c.t.stand_still(true);
        assert_eq!((c.t.frozen_blocks().len(), c.t.stored_cost()), (0, stored), "nothing goes when it begins");
        let mut most = 0;
        for _ in 0..1000 {
            c.row(&"x".repeat(100), z);
            most = most.max(c.t.stored_cost());
        }
        assert!(most <= stored + open_cap(stored) + 4096, "{most} from {stored}");
        assert!(c.t.frozen_blocks().iter().all(|b| b.cost <= open_cap(stored) + 4096), "premise: the first has gone");
    }

    #[test]
    fn what_a_reader_holds_counts_against_the_budget() {
        let mut c = Tc1b::new();
        for i in 0..8 {
            let z = c.zone();
            c.row(&alloc::format!("row {i}"), z);
            c.close();
        }
        let (blocks, stored) = (c.t.frozen_blocks().len(), c.t.stored_cost());
        let first = c.t.frozen_blocks()[0].cost;
        // Room for the first block's bytes, and no more.
        c.t.set_max_cost(stored + first);
        c.t.set_held_beside(first);
        assert_eq!(c.t.frozen_blocks().len(), blocks, "just fits");
        c.t.set_held_beside(first + 1);
        assert_eq!(c.t.frozen_blocks().len(), blocks - 1, "the oldest block makes room");
        assert_eq!((c.t.blocks_dropped(), c.t.rows_dropped(), c.t.stored_cost()), (1, 1, stored - first));
        // Until it is let go, everything that lands makes room for it too.
        let z = c.zone();
        c.row(&"x".repeat(200), z);
        c.close();
        assert!(c.t.frozen_blocks().len() < blocks, "the new block cost older ones");
        assert!(c.t.stored_cost() + first < c.t.max_cost(), "held stays counted");
        c.t.set_held_beside(0);
        let n = c.t.frozen_blocks().len();
        let z = c.zone();
        c.row("y", z);
        c.close();
        assert_eq!(c.t.frozen_blocks().len(), n + 1, "and is counted no more");
        let gone = c.t.blocks_dropped();
        c.t.forget(&BTreeSet::new());
        assert_eq!(c.t.blocks_dropped(), gone + n as u64 + 1, "a forget drops them all");
    }

    #[test]
    fn rows_dropped_counts_the_rows_of_the_budget_and_of_the_forget() {
        let mut t = Transcript::with_caps(daylight(), 2, 1 << 20, 10_000);
        let zone = |t: &mut Transcript, lines: &str| {
            t.feed(&frames(&[
                F::Open(Op::Zone, &[("k", "output")]),
                F::Text(lines),
                F::Close(Op::Zone),
            ]));
        };
        zone(&mut t, "a\nb\nc\n");
        zone(&mut t, "d\n");
        assert_eq!(t.rows_dropped(), 0);
        zone(&mut t, "e\nf\n");
        assert_eq!(
            t.rows_dropped(),
            3,
            "the budget dropped the three-line block"
        );
        t.feed(&frames(&[
            F::Open(Op::Zone, &[("k", "output")]),
            F::Text("g\n"),
        ]));
        t.forget(&BTreeSet::new());
        assert_eq!(
            t.rows_dropped(),
            3 + 1 + 2 + 1,
            "every frozen row and the open zone's"
        );
    }

    #[test]
    fn a_forget_ends_within_the_budget() {
        // One frozen block, which the budget's one-block floor keeps however
        // small the budget, and the ring names it. Its husk has no floor, and
        // a husk can cost more than the block it was.
        let mut c = Tc1b::new();
        let s = c.zone();
        let a = c.t.open_block().id;
        c.row("a", s);
        c.zone();
        c.t.set_max_cost(1);
        assert_eq!(c.t.frozen_blocks().len(), 1, "premise: the floor keeps A");
        c.t.forget(&c.spans.named());
        assert!(
            c.t.block_by_id(a).is_none(),
            "the forget itself evicted A's husk"
        );
        assert!(c.t.stored_cost <= 1, "{}", c.t.stored_cost);
    }

    #[test]
    fn forget_empties_a_byte_fed_zones_open_pre_and_table() {
        // The console's zone gathers a pre's lines and a table's rows until
        // they close; gathered before the chord, they are history.
        let mut t = Transcript::new(daylight());
        t.feed(&frames(&[
            F::Open(Op::Zone, &[("k", "output")]),
            F::Open(Op::Pre, &[]),
            F::Text("old pre\n"),
        ]));
        t.forget(&BTreeSet::new());
        t.feed(&frames(&[F::Text("new pre\n"), F::Close(Op::Pre)]));
        let Some(Item::Pre(lines)) = t.open_block().items.last() else {
            panic!("the pre closed into the zone")
        };
        let texts: Vec<String> = lines.iter().map(line_str).collect();
        assert_eq!(texts, ["new pre"]);
        // A header table: the header and a body row finish, and a third row
        // is half written when the chord comes.
        t.feed(&frames(&[
            F::Open(Op::Table, &[("cols", "ll"), ("hdr", "1")]),
            F::Open(Op::Row, &[]),
            F::Open(Op::Cell, &[]),
            F::Text("head"),
            F::Close(Op::Cell),
            F::Close(Op::Row),
            F::Text("\n"),
            F::Open(Op::Row, &[]),
            F::Open(Op::Cell, &[]),
            F::Text("old"),
            F::Close(Op::Cell),
            F::Close(Op::Row),
            F::Text("\n"),
            F::Open(Op::Row, &[]),
            F::Open(Op::Cell, &[]),
            F::Text("k1"),
            F::Close(Op::Cell),
        ]));
        t.forget(&BTreeSet::new());
        t.feed(&frames(&[
            F::Open(Op::Cell, &[]),
            F::Text("k2"),
            F::Close(Op::Cell),
            F::Close(Op::Row),
            F::Text("\n"),
            F::Open(Op::Row, &[]),
            F::Open(Op::Cell, &[]),
            F::Text("new"),
            F::Close(Op::Cell),
            F::Close(Op::Row),
            F::Text("\n"),
            F::Close(Op::Table),
        ]));
        let Some(Item::Table(tb)) = t.open_block().items.last() else {
            panic!("the table closed into the zone")
        };
        let rows: Vec<Vec<String>> = tb
            .rows
            .iter()
            .map(|r| r.iter().map(|c| c.iter().map(|x| x.ch).collect()).collect())
            .collect();
        assert_eq!(
            rows,
            [alloc::vec!["k1", "k2"], alloc::vec!["new"]],
            "the finished rows went; the row being written stayed whole"
        );
        assert!(!tb.hdr, "the header row went with them: `k1` is no header");
    }

    #[test]
    fn a_bare_obj_costs_its_slot_and_objects_alone_freeze_the_open_block() {
        let mut t = Transcript::new(daylight());
        t.feed(&frames(&[
            F::Open(Op::Zone, &[("k", "output")]),
            F::Open(Op::Obj, &[]),
            F::Close(Op::Obj),
        ]));
        assert_eq!(t.open_block().objs.len(), 1);
        assert_eq!(t.open_block().cost, OBJ_OVERHEAD, "a bare obj is not free");
        // Objects with long refs and no text: the open block's cap binds them,
        // so the budget can reach what they hold.
        let long = "r".repeat(1000);
        let mut t = Transcript::with_caps(daylight(), 1000, 1 << 20, 10_000);
        t.feed(&frames(&[F::Open(Op::Zone, &[("k", "output")])]));
        let cap = t.max_open_cost;
        let mut fed = 0;
        while t.frozen_blocks().is_empty() && fed < 5000 {
            t.feed(&frames(&[
                F::Open(Op::Obj, &[("type", "path"), ("ref", long.as_str())]),
                F::Close(Op::Obj),
            ]));
            fed += 1;
        }
        assert!(
            !t.frozen_blocks().is_empty(),
            "objects alone froze the open block ({} fed)",
            fed
        );
        let one = OBJ_OVERHEAD + "path".len() + long.len();
        assert!(
            t.frozen_blocks()[0].cost <= cap + one + BLOCK_OVERHEAD,
            "the frozen block holds at most one obj past the cap, beside itself: {} against {}",
            t.frozen_blocks()[0].cost,
            cap
        );
    }

    #[test]
    fn a_continuation_keeps_the_running_command() {
        // The block cap freezes a long command's output mid-run; the rest goes
        // on in a continuation, and the command is still running.
        let mut t = Transcript::with_caps(daylight(), 1000, 1 << 20, 3);
        t.feed(&frames(&[
            F::Open(Op::Zone, &[("k", "output")]),
            F::Point(Op::Mark, &[("k", "cmd"), ("text", "make")]),
            F::Text("1\n2\n3\n4\n"),
        ]));
        assert!(
            !t.frozen_blocks().is_empty(),
            "premise: the line cap froze the block"
        );
        assert!(t.open_block().continuation);
        assert!(t.running(), "the job still runs");
        assert_eq!(t.last_command(), Some("make"));
        let live = |t: &Transcript| {
            t.frozen_blocks().iter().map(|b| b.cost).sum::<usize>() + t.open_block().cost
        };
        assert_eq!(t.stored_cost, live(&t), "the carried mark is charged");
        t.feed(&frames(&[F::Point(
            Op::Mark,
            &[("k", "exit"), ("code", "0")],
        )]));
        assert!(!t.running(), "its exit ends it");
    }

    #[test]
    fn a_named_bare_obj_keeps_resolving_through_its_husk() {
        // An obj with neither type nor ref is still an object: the cells it
        // covers keep the look it gave them.
        let mut c = Tc1b::new();
        c.zone();
        let a = c.t.open_block().id;
        c.frame(&|b| wire::open(b, Op::Obj, &[]));
        c.frame(&|b| wire::close(b, Op::Obj));
        c.close();
        c.zone();
        assert_eq!(
            c.t.obj_in_block(a, 1),
            Some(("", "")),
            "premise: it resolves while frozen"
        );
        c.t.forget(&c.spans.named());
        assert_eq!(
            c.t.obj_in_block(a, 1),
            Some(("", "")),
            "and through the husk"
        );
    }

    #[test]
    fn a_forget_takes_the_last_exit_label_with_its_command() {
        let mut t = Transcript::new(daylight());
        t.feed(&frames(&[
            F::Open(Op::Zone, &[("k", "output")]),
            F::Point(Op::Mark, &[("k", "cmd"), ("text", "false")]),
            F::Point(Op::Mark, &[("k", "exit"), ("code", "1")]),
            F::Close(Op::Zone),
        ]));
        assert_eq!(
            (t.last_command(), t.last_exit_code()),
            (Some("false"), Some(1))
        );
        t.forget(&BTreeSet::new());
        assert_eq!(
            (t.last_command(), t.last_exit_code()),
            (None, None),
            "no `exit 1` for a command the history no longer holds"
        );
    }

    #[test]
    fn husks_are_found_whatever_order_their_blocks_froze_in() {
        // An injected image freezes ahead of the block open when it came, so
        // the frozen deque is not in id order; the husk store must be.
        let mut c = Tc1b::new();
        let s = c.zone();
        let a = c.t.open_block().id;
        c.row("a", s);
        assert!(c.t.inject_image(1, 1, alloc::vec![0]));
        let img = c.t.frozen_blocks().back().expect("the image").id;
        c.zone();
        let ids: Vec<u64> = c.t.frozen_blocks().iter().map(|b| b.id).collect();
        assert_eq!(ids, [img, a], "premise: frozen out of id order");
        let named: BTreeSet<(u64, u16)> = [(a, 0), (img, 0)].into_iter().collect();
        c.t.forget(&named);
        assert!(c.t.block_by_id(a).is_some() && c.t.block_by_id(img).is_some());
    }

    #[test]
    fn a_forget_mid_table_leaves_a_tiles_tag_state_alone() {
        // A tile's table accumulator holds no text, only the state its grid's
        // cells are tagged under: the column a cell sits in, and whether its
        // row is the header. A forget mid-row restarts neither.
        let mut c = Tc1b::new();
        c.zone();
        c.frame(&|b| wire::open(b, Op::Table, &[("cols", "ll"), ("hdr", "1")]));
        for _ in 0..2 {
            c.frame(&|b| wire::open(b, Op::Row, &[]));
            c.frame(&|b| wire::open(b, Op::Cell, &[]));
            c.frame(&|b| wire::close(b, Op::Cell));
            c.frame(&|b| wire::close(b, Op::Row));
        }
        c.frame(&|b| wire::open(b, Op::Row, &[]));
        c.frame(&|b| wire::open(b, Op::Cell, &[]));
        c.frame(&|b| wire::close(b, Op::Cell));
        c.t.forget(&BTreeSet::new());
        let s = c.frame(&|b| wire::open(b, Op::Cell, &[]));
        let tag = c.spans.get(s).expect("noted");
        assert_ne!(tag.em & TAG_CELL, 0, "premise: inside a cell");
        assert_eq!(tag_col(tag.hdr), 1, "the row's second cell, not its first again");
        assert_eq!(tag.em & TAG_ROW_HDR, 0, "a body row, not a header again");
    }

    #[test]
    fn a_tile_block_frozen_mid_pre_adds_no_row_and_keeps_the_pre() {
        // The block cap freezing a tile's open block mid-pre adds no item (an
        // empty fence was a history row no scrolled line added, so every row
        // before it resolved one row off), and the pre goes on in the
        // continuation: the frames after the freeze still tag it.
        let mut c = Tc1b::new();
        c.t = Transcript::with_caps(daylight(), 1000, 1 << 20, 2);
        c.t.set_cells_mode(true);
        let z = c.zone();
        c.row("one", z);
        let p = c.frame(&|b| wire::open(b, Op::Pre, &[]));
        c.row("pre a", p);
        assert_eq!(c.t.frozen_blocks().len(), 1, "premise: the cap froze the block mid-pre");
        let q = c.path("/bin");
        c.row("pre b", q);
        let blocks: Vec<&Block> = c
            .t
            .frozen_blocks()
            .iter()
            .chain(core::iter::once(c.t.open_block()))
            .collect();
        assert!(
            !blocks
                .iter()
                .any(|b| b.items.iter().any(|it| matches!(it, Item::Pre(l) if l.is_empty()))),
            "no empty fence"
        );
        let rows: Vec<usize> = blocks.iter().map(|b| b.flat_rows()).collect();
        assert_eq!(rows, [2, 1], "one and the fence holding pre a, the fence holding pre b");
        let at = |b: usize, item, row| Some(LineAt { block: blocks[b].id, item, row });
        assert_eq!([c.t.landed(0), c.t.landed(1), c.t.landed(2)], [at(0, 0, usize::MAX), at(0, 1, 0), at(1, 0, 0)]);
        let Some(Item::Pre(lines)) = c.t.open_block().items.last() else {
            panic!("pre b is a pre line: the pre went on past the freeze")
        };
        assert_eq!(line_str(&lines[0]), "pre b");
    }

    #[test]
    fn a_pre_with_nothing_gathered_leaves_no_fence_at_a_freeze() {
        // A byte-fed pre still empty when the block cap freezes its block
        // leaves no empty fence behind in the frozen block.
        let mut t = Transcript::with_caps(daylight(), 1000, 1 << 20, 10_000);
        t.feed(&frames(&[
            F::Open(Op::Zone, &[("k", "output")]),
            F::Text("before\n"),
            F::Open(Op::Pre, &[]),
        ]));
        t.set_max_cost(1);
        assert_eq!(t.frozen_blocks().len(), 1, "premise: the cap froze the block mid-pre");
        assert!(
            !t.frozen_blocks()
                .iter()
                .chain(core::iter::once(t.open_block()))
                .any(|b| b.items.iter().any(|it| matches!(it, Item::Pre(l) if l.is_empty()))),
            "no empty fence"
        );
    }

    #[test]
    fn a_tile_table_goes_on_across_a_continuation() {
        // The block cap freezing a tile's open block mid-table keeps the
        // table open: a row written after the freeze is still the same
        // table's, laid by its spec.
        let mut c = Tc1b::new();
        c.t = Transcript::with_caps(daylight(), 1000, 1 << 20, 1);
        c.t.set_cells_mode(true);
        c.zone();
        c.frame(&|b| wire::open(b, Op::Table, &[("cols", "rl")]));
        let row = |c: &mut Tc1b, a: &str, b: &str| {
            c.frame(&|w| wire::open(w, Op::Row, &[]));
            let s0 = c.frame(&|w| wire::open(w, Op::Cell, &[]));
            c.frame(&|w| wire::close(w, Op::Cell));
            let s1 = c.frame(&|w| wire::open(w, Op::Cell, &[]));
            c.frame(&|w| wire::close(w, Op::Cell));
            c.frame(&|w| wire::close(w, Op::Row));
            let mut cells = Tc1b::cells(a, s0);
            cells.extend(Tc1b::cells(" ", 0));
            cells.extend(Tc1b::cells(b, s1));
            c.t.push_scrolled_rows(&[cells], &[false], &c.spans);
        };
        row(&mut c, "a1", "b1");
        assert_eq!(c.t.frozen_blocks().len(), 1, "premise: the cap froze the block mid-table");
        row(&mut c, "a2", "b2");
        let tables: Vec<&TableModel> = c
            .t
            .frozen_blocks()
            .iter()
            .chain(core::iter::once(c.t.open_block()))
            .flat_map(|b| b.items.iter())
            .filter_map(|it| match it {
                Item::Table(t) => Some(t),
                _ => None,
            })
            .collect();
        assert_eq!(tables.len(), 2, "each row laid as a table row");
        assert!(
            tables.iter().all(|t| t.cols == b"rl" && t.src == tables[0].src),
            "one table, its spec kept across the freeze"
        );
    }

    #[test]
    fn an_obj_past_the_block_cap_leaves_the_line_it_is_in_whole() {
        // Objects mid-line take the open block past its cap: the line is not
        // cut there, the objects past the cap lose their link, and the line's
        // own push freezes the block.
        let mut t = Transcript::with_caps(daylight(), 1000, 1 << 20, 10_000);
        let long = "r".repeat(1000);
        let obj = |text: &'static str| {
            frames(&[
                F::Open(Op::Obj, &[("type", "path"), ("ref", long.as_str())]),
                F::Text(text),
                F::Close(Op::Obj),
            ])
        };
        t.feed(&frames(&[F::Open(Op::Zone, &[("k", "output")]), F::Text("start ")]));
        let cap = t.max_open_cost;
        let mut fed = 0;
        while t.open_block().cost < cap && fed < 5000 {
            t.feed(&obj("x"));
            fed += 1;
        }
        assert!(t.open_block().cost >= cap, "premise: the objects took the block past its cap");
        for _ in 0..3 {
            t.feed(&obj("y"));
        }
        assert!(t.frozen_blocks().is_empty(), "no freeze mid-line");
        assert_eq!(t.open_block().objs.len(), fed, "the three past the cap are unlinked");
        t.feed(&frames(&[F::Text(" end\n")]));
        let b = t.frozen_blocks().front().expect("the line's push froze the block");
        assert_eq!(
            Tc1b::texts(b),
            [alloc::format!("start {}yyy end", "x".repeat(fed))],
            "the line landed whole"
        );
    }

    #[test]
    fn an_obj_past_the_block_cap_leaves_the_table_it_is_in_whole() {
        let mut t = Transcript::with_caps(daylight(), 1000, 1 << 20, 10_000);
        let long = "r".repeat(1000);
        t.feed(&frames(&[
            F::Open(Op::Zone, &[("k", "output")]),
            F::Open(Op::Table, &[("cols", "l")]),
        ]));
        let per = OBJ_OVERHEAD + "path".len() + long.len();
        let rows = t.max_open_cost / per + 4;
        for _ in 0..rows {
            t.feed(&frames(&[
                F::Open(Op::Row, &[]),
                F::Open(Op::Cell, &[]),
                F::Open(Op::Obj, &[("type", "path"), ("ref", long.as_str())]),
                F::Text("x"),
                F::Close(Op::Obj),
                F::Close(Op::Cell),
                F::Close(Op::Row),
                F::Text("\n"),
            ]));
        }
        assert!(t.open_block().cost >= t.max_open_cost, "premise: past the cap mid-table");
        assert!(t.frozen_blocks().is_empty(), "no freeze mid-table");
        t.feed(&frames(&[F::Close(Op::Table)]));
        let tables: Vec<&TableModel> = t
            .frozen_blocks()
            .iter()
            .chain(core::iter::once(t.open_block()))
            .flat_map(|b| b.items.iter())
            .filter_map(|it| match it {
                Item::Table(tb) => Some(tb),
                _ => None,
            })
            .collect();
        assert_eq!(tables.len(), 1, "one table");
        assert_eq!(tables[0].rows.len(), rows, "with every row");
    }

    #[test]
    fn a_dropped_block_takes_its_charges_out_of_the_budget() {
        // A zone-less byte-fed block holding objects and no line is dropped
        // at its freeze; what it was charged goes with it.
        let live = |t: &Transcript| {
            t.frozen_blocks().iter().map(|b| b.cost).sum::<usize>()
                + t.open_block().cost
                + t.husks.iter().map(|h| h.block.cost).sum::<usize>()
        };
        let mut t = Transcript::new(daylight());
        t.feed(&frames(&[
            F::Open(Op::Obj, &[("type", "path"), ("ref", "/a")]),
            F::Close(Op::Obj),
            F::Open(Op::Obj, &[("type", "path"), ("ref", "/b")]),
            F::Close(Op::Obj),
        ]));
        assert!(t.open_block().cost > 0, "premise: the objects were charged");
        t.feed(&frames(&[F::Open(Op::Zone, &[("k", "output")])]));
        assert!(t.frozen_blocks().is_empty(), "premise: the block was dropped");
        assert_eq!(t.stored_cost, live(&t));
    }

    #[test]
    fn past_the_scroll_line_ring_a_row_falls_back_and_the_oldest_remembered_resolves() {
        // More lines than the ring remembers within one refresh window.
        // Each line its own zone, so the budget evicts the oldest meanwhile.
        let mut c = Tc1b::new();
        c.t = Transcript::with_caps(daylight(), SCROLL_LINES_MAX + 66, 1 << 20, 10_000);
        c.t.set_cells_mode(true);
        let n = SCROLL_LINES_MAX + 76;
        for i in 0..n {
            let z = c.zone();
            c.row(&alloc::format!("r{}", i), z);
            c.close();
        }
        let ids: Vec<u64> = c.t.frozen_blocks().iter().filter(|b| b.flat_rows() == 1).map(|b| b.id).collect();
        assert_eq!(ids.len(), n - 10, "premise: the budget evicted the ten oldest lines");
        let block = |a: usize| c.t.landed(a as u64).map(|l| l.block);
        assert_eq!(block(76), Some(ids[66]), "the oldest remembered, less the ten evicted");
        assert_eq!(block(75), block(76), "one older than the ring is taken for that");
        assert_eq!(block(n - 1), ids.last().copied(), "the newest");
    }

    #[test]
    fn a_forget_blanks_the_objects_only_forgotten_rows_used() {
        let mut c = Tc1b::new();
        c.zone();
        let a_obj = c.path("/a");
        c.close();
        // A is no more than its objects: a row written under one of them lands
        // in the open block, and the object is copied.
        c.t.forget(&c.spans.named());
        c.zone();
        let open_id = c.t.open_block().id;
        c.row("from a", a_obj);
        c.path("/b");
        let d_obj = c.path("/d");
        c.row("d", d_obj);
        c.frame(&|b| wire::open(b, Op::Obj, &[("type", "path"), ("ref", "/c")]));
        let refs = |t: &Transcript| -> Vec<String> {
            t.open_block().objs.iter().map(|o| String::from(&*o.refv)).collect()
        };
        assert_eq!(refs(&c.t), ["/a", "/b", "/d", "/c"], "premise");
        // /d's frames age out of the ring (later frames take their slots).
        for s in [d_obj, d_obj + 1] {
            c.spans.note(s + SPAN_MAP_ENTRIES as u32, SpanTag::default());
        }
        let named = c.spans.named();
        assert!(!named.contains(&(open_id, 3)), "premise: the ring no longer names /d");
        assert!(named.contains(&(open_id, 2)), "premise: it still names /b");
        c.t.forget(&named);
        assert_eq!(
            refs(&c.t),
            ["", "/b", "", "/c"],
            "the copy and /d only forgotten rows used; the ring names /b; /c is an open span"
        );
        // /a itself stays in A's husk: the ring still names A's frame.
        assert!(!c.t.objs().any(|(_, r)| r == "/d"), "/d is gone from the transcript");
        assert_eq!(
            c.t.open_block().cost,
            4 * OBJ_OVERHEAD + 2 * "path".len() + "/b".len() + "/c".len()
        );
    }

    #[test]
    fn an_obj_past_the_block_cap_leaves_the_pre_it_is_in_whole() {
        let mut t = Transcript::with_caps(daylight(), 1000, 1 << 20, 10_000);
        let long = "r".repeat(1000);
        t.feed(&frames(&[
            F::Open(Op::Zone, &[("k", "output")]),
            F::Open(Op::Pre, &[]),
        ]));
        let per = OBJ_OVERHEAD + "path".len() + long.len();
        let lines = t.max_open_cost / per + 4;
        for _ in 0..lines {
            t.feed(&frames(&[
                F::Open(Op::Obj, &[("type", "path"), ("ref", long.as_str())]),
                F::Text("x"),
                F::Close(Op::Obj),
                F::Text("\n"),
            ]));
        }
        assert!(t.open_block().cost >= t.max_open_cost, "premise: past the cap mid-pre");
        assert!(t.frozen_blocks().is_empty(), "no freeze mid-pre");
        t.feed(&frames(&[F::Close(Op::Pre)]));
        let fences: Vec<usize> = t
            .frozen_blocks()
            .iter()
            .chain(core::iter::once(t.open_block()))
            .flat_map(|b| b.items.iter())
            .filter_map(|it| match it {
                Item::Pre(l) => Some(l.len()),
                _ => None,
            })
            .collect();
        assert_eq!(fences, [lines], "one fence, every line");
    }

    #[test]
    fn a_tiles_objects_past_the_block_cap_freeze_it_inside_a_table() {
        // A tile's text is on its grid and its table goes on across a
        // continuation, so a freeze at an object splits nothing: every object
        // keeps its link.
        let mut c = Tc1b::new();
        c.zone();
        c.frame(&|b| wire::open(b, Op::Table, &[("cols", "l")]));
        let long = "r".repeat(1000);
        let mut fed = 0;
        while c.t.frozen_blocks().is_empty() && fed < 5000 {
            c.path(&long);
            fed += 1;
        }
        assert!(
            !c.t.frozen_blocks().is_empty(),
            "objects alone froze the block ({} fed)",
            fed
        );
        let linked: usize = c
            .t
            .frozen_blocks()
            .iter()
            .chain(core::iter::once(c.t.open_block()))
            .map(|b| b.objs.iter().filter(|o| !o.refv.is_empty()).count())
            .sum();
        assert_eq!(linked, fed, "none lost its link");
    }

    #[test]
    fn a_forget_keeps_the_objects_the_pending_line_and_the_row_being_written_use() {
        let refs = |t: &Transcript| -> Vec<String> {
            t.open_block().objs.iter().map(|o| String::from(&*o.refv)).collect()
        };
        let mut t = Transcript::new(daylight());
        t.feed(&frames(&[
            F::Open(Op::Zone, &[("k", "output")]),
            F::Open(Op::Obj, &[("type", "path"), ("ref", "/old")]),
            F::Text("old"),
            F::Close(Op::Obj),
            F::Text("\n"),
            F::Open(Op::Obj, &[("type", "path"), ("ref", "/pending")]),
            F::Text("pending"),
            F::Close(Op::Obj),
        ]));
        t.forget(&BTreeSet::new());
        assert_eq!(refs(&t), ["", "/pending"], "the pending line still uses its object");
        // A table's finished row is history; the row still being written is not.
        let mut t = Transcript::new(daylight());
        t.feed(&frames(&[
            F::Open(Op::Zone, &[("k", "output")]),
            F::Open(Op::Table, &[("cols", "l")]),
            F::Open(Op::Row, &[]),
            F::Open(Op::Cell, &[]),
            F::Open(Op::Obj, &[("type", "path"), ("ref", "/done")]),
            F::Text("done"),
            F::Close(Op::Obj),
            F::Close(Op::Cell),
            F::Close(Op::Row),
            F::Open(Op::Row, &[]),
            F::Open(Op::Cell, &[]),
            F::Open(Op::Obj, &[("type", "path"), ("ref", "/writing")]),
            F::Text("writing"),
            F::Close(Op::Obj),
            F::Close(Op::Cell),
        ]));
        t.forget(&BTreeSet::new());
        assert_eq!(refs(&t), ["", "/writing"], "the row still being written uses its object");
        // An obj span opened with nothing written under it yet: only the obj
        // stack holds it (the console has no ring), and the text still to
        // come must link to it.
        let mut t = Transcript::new(daylight());
        t.feed(&frames(&[
            F::Open(Op::Zone, &[("k", "output")]),
            F::Open(Op::Obj, &[("type", "path"), ("ref", "/open")]),
        ]));
        t.forget(&BTreeSet::new());
        assert_eq!(refs(&t), ["/open"], "the open span keeps its object");
    }
}

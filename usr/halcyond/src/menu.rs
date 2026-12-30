// menu -- the obj verb menu, the thinking half (HALCYON.md 5/6 + 13.6
// "Menus -- THE GATE"; BEACON.md 7). Pure: obj runs are read off the
// transcript model, the verb table comes in as parsed rules, a display list
// goes out. The surface, the `menu place` verb and the event pump are the
// bin's `menuset` (the 13.1 split).
//
// AN OBJ RUN is the cells of one transcript row that share one obj index
// (`Style.obj`, idx+1 into the block's obj table). An index is minted per
// `obj` frame and never shared, so the index IS the run's identity and the
// selection can name a run by (row, index) alone. `w`/`b` step runs across
// rows; Enter opens the menu for the selected run; a click on a run's
// glyphs opens the same menu (the last frame's laid geometry is the hit
// map). The menu shows the obj's TYPE and its RESOLVED ref first -- the
// anti-clickjack corollary: the text said one thing, the ref says another,
// the user sees the ref -- then the verbs the table offers for the type.

use alloc::collections::BTreeSet;
use alloc::string::String;
use alloc::vec::Vec;

use beacon::verbs::{expand, is_internal, rules_for, Rule};
use cartoon::{Cartoon, Op};

use crate::chrome::NAME_PX;
use crate::layout::{run_width, LaidBlock, Sheet};
use crate::raster::{GlyphSource, FACE_BODY, FACE_MONO};
use crate::select::{FlatRow, Rows, Sel};
use crate::transcript::{Block, Item, TCell, Transcript};

fn block_of(t: &Transcript, block: usize) -> Option<&Block> {
    if block == usize::MAX {
        Some(t.open_block())
    } else {
        t.frozen_blocks().get(block)
    }
}

fn obj_in(b: &Block, c: &TCell) -> u16 {
    b.styles.get(c.style as usize).map_or(0, |s| s.obj)
}

/// The obj runs of one flat row, each by its obj index, in cell order (a table
/// row's cells are walked in order; the plain realization's padding carries no
/// obj). A `pre` is one row, so they are those of all its lines, and one that
/// goes on in the next line is one run (unless its rows left the grid after
/// its block had closed: each brought a copy of the object along). So is one
/// that goes on after another inside it: each is met once, where it begins.
pub fn runs_on_row(t: &Transcript, fr: FlatRow) -> Vec<u16> {
    let (mut runs, mut met) = (Vec::new(), BTreeSet::new());
    let Some(b) = block_of(t, fr.block) else { return runs };
    let mut push = |cells: &[TCell]| {
        for obj in cells.iter().map(|c| obj_in(b, c)) {
            if obj != 0 && runs.last() != Some(&obj) && met.insert(obj) {
                runs.push(obj);
            }
        }
    };
    match b.items.get(fr.item) {
        Some(Item::Line(l)) => push(&l.cells),
        Some(Item::Table(tb)) => tb.rows.get(fr.row).into_iter().flatten().for_each(|cell| push(cell)),
        Some(Item::Pre(lines)) => lines.iter().for_each(|l| push(&l.cells)),
        _ => {}
    }
    runs
}

/// Where the laid lines of the run `obj` on the row `fr` say that they come
/// from: the row, and in a `pre` the first of its lines that has the run.
pub fn run_line(t: &Transcript, fr: FlatRow, obj: u16) -> FlatRow {
    let item = block_of(t, fr.block).and_then(|b| Some((b, b.items.get(fr.item)?)));
    let Some((b, Item::Pre(lines))) = item else { return fr };
    let line = lines.iter().position(|l| l.cells.iter().any(|c| obj_in(b, c) == obj));
    FlatRow { row: line.unwrap_or(fr.row), ..fr }
}

/// The run that Enter is for on the cursor's row `fr`: the selected one, else
/// the row's first. `true` when its menu may open now. A `pre` is one row of many
/// lines, so its first run may be out of sight; and a selection that lost its run
/// had marked another. Nothing said that the key would be for this one then: it
/// is only selected, and the next Enter opens the menu.
pub fn run_to_act(
    t: &Transcript,
    fr: FlatRow,
    sel: &Sel,
    runs: impl FnOnce() -> Vec<u16>,
) -> Option<(u16, bool)> {
    if let Some(obj) = sel.run() {
        return Some((obj, true));
    }
    let pre = matches!(block_of(t, fr.block).and_then(|b| b.items.get(fr.item)), Some(Item::Pre(_)));
    runs().first().map(|&obj| (obj, !pre && !sel.lost_its_run()))
}

/// Where the menu of a run opens that shows `h` high at `y`: under it, and on the
/// surface also when the key came before the frame that brings the run into view.
pub fn under_run(y: i32, h: i32, surf_h: i32) -> i32 {
    y.saturating_add(h).clamp(0, surf_h.max(0))
}

/// The (type, resolved ref) of obj index `obj` in `block`.
pub fn obj_of(t: &Transcript, block: usize, obj: u16) -> Option<(&str, &str)> {
    let b = block_of(t, block)?;
    let o = b.objs.get((obj as usize).checked_sub(1)?)?;
    Some((&*o.ty, &*o.refv))
}

/// Step the run selection: from (cursor row, selected run or none) to the
/// next (`forward`) or previous run, crossing rows. None = no run that way.
pub fn step_run(
    t: &Transcript,
    rows: &Rows,
    cursor: usize,
    cur: Option<u16>,
    forward: bool,
) -> Option<(usize, u16)> {
    step_run_with(t, rows, cursor, cur, forward, |fr| runs_on_row(t, fr))
}

/// `step_run` over any row source: `runs` gives a row's obj runs (a tile's
/// grid rows have theirs in the cell spans, not the transcript -- H-4d).
pub fn step_run_with(
    t: &Transcript,
    rows: &Rows,
    cursor: usize,
    cur: Option<u16>,
    forward: bool,
    runs: impl Fn(FlatRow) -> Vec<u16>,
) -> Option<(usize, u16)> {
    let mut row = cursor.min(rows.len().checked_sub(1)?);
    let mut fr = rows.get(t, row)?;
    // Within the cursor row first.
    let here = runs(fr);
    let at = cur.and_then(|o| here.iter().position(|&r| r == o));
    let next_here = match (at, forward) {
        (Some(i), true) => here.get(i + 1),
        (Some(i), false) => i.checked_sub(1).and_then(|j| here.get(j)),
        (None, true) => here.first(),
        (None, false) => None,
    };
    if let Some(&obj) = next_here {
        return Some((row, obj));
    }
    // Then the following rows, in the step direction.
    loop {
        fr = rows.next_to(t, fr, forward)?;
        row = if forward { row + 1 } else { row - 1 };
        let runs = runs(fr);
        if let Some(&obj) = if forward { runs.first() } else { runs.last() } {
            return Some((row, obj));
        }
    }
}

/// The run's pixel rect within a laid block (block-relative): the union of
/// its segs across the (possibly wrapped) lines of its item/row. One that is
/// right of the tile has no seg: it is at the edge, without a width. None when
/// the run laid nothing (evicted / clipped away).
pub fn run_rect(
    laid: &LaidBlock,
    item: usize,
    row: usize,
    obj: u16,
) -> Option<(i32, i32, i32, i32)> {
    let mut acc: Option<(i32, i32, i32, i32)> = None; // x0, y0, x1, y1
    let mut cut = None;
    for line in laid.lines.iter() {
        if line.src_item != item || line.src_row != row {
            continue;
        }
        if line.cut.from < line.cut.to {
            cut = Some((line.cut.x, line.y, line.cut.x, line.y + line.h));
        }
        for seg in line.segs.iter() {
            if seg.obj != obj || seg.is_empty() {
                continue;
            }
            let (x0, y0, x1, y1) = (seg.x, line.y, seg.x_end, line.y + line.h);
            acc = Some(match acc {
                None => (x0, y0, x1, y1),
                Some((ax0, ay0, ax1, ay1)) => (ax0.min(x0), ay0.min(y0), ax1.max(x1), ay1.max(y1)),
            });
        }
    }
    acc.or(cut).map(|(x0, y0, x1, y1)| (x0, y0, x1 - x0, y1 - y0))
}

/// Hit-test a block-relative point against a laid block: the obj run under
/// it, as (item, row, obj). None off any obj glyph.
pub fn hit_run(laid: &LaidBlock, x: i32, y: i32) -> Option<(usize, usize, u16)> {
    for line in laid.lines.iter() {
        if y < line.y || y >= line.y + line.h {
            continue;
        }
        for seg in line.segs.iter() {
            if seg.obj != 0 && x >= seg.x && x < seg.x_end {
                return Some((line.src_item, line.src_row, seg.obj));
            }
        }
    }
    None
}

/// What choosing a menu item does.
#[derive(Clone, PartialEq, Eq, Debug)]
pub enum Action {
    /// A command line for the shell (the expanded template).
    Command(String),
    /// A renderer-internal action (`#...`; test levers only).
    Internal(String),
}

#[derive(Clone, PartialEq, Eq, Debug)]
pub struct MenuItem {
    pub label: String,
    pub action: Action,
    /// HALCYON-INSTRUMENT 14.2 / 14.9: an unavailable item is shown
    /// disabled -- `dim` ink, no fill, no mark, skipped by the keyboard,
    /// still legible -- never hidden.
    pub enabled: bool,
    /// A 1 px `separator` rule above this item (14.2).
    pub separator_before: bool,
    /// What is in force: a check at the right end of its row, as in the theme picker (14.2).
    pub checked: bool,
}

impl MenuItem {
    pub fn new(label: &str, action: Action) -> MenuItem {
        MenuItem {
            label: String::from(label),
            action,
            enabled: true,
            separator_before: false,
            checked: false,
        }
    }
}

/// The open menu: the obj's type + resolved ref, the offered verbs, the
/// selected index.
#[derive(Clone, PartialEq, Eq, Debug)]
pub struct Menu {
    pub ty: String,
    pub refv: String,
    pub items: Vec<MenuItem>,
    pub sel: usize,
    /// The first item in view when the list was last painted (`item_window`).
    pub top: usize,
    pub pointer: Pointer,
}

/// Whether the pointer has an effect in a card yet: a menu, the theme picker, a
/// dialog. One can open under it, and the second press of a double click, or a
/// tremor of the hand, would choose or select what nobody looked at.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Pointer {
    /// Not seen yet: it is held at the first place that it is seen at.
    Unseen,
    /// It opened the menu: it is where the menu was asked for (`Menu::place`).
    Opener,
    /// No effect until it has been farther than HOLD_SLOP from this point.
    Held(i32, i32),
    Free,
}

/// How far the hand may drift between the presses of a double click, logical.
/// The compositor's own measure for one is 4 px of the display.
pub(crate) const HOLD_SLOP: i32 = 8;

impl Pointer {
    /// The pointer is at (x, y) of the card: whether it has an effect there.
    pub fn moved_to(&mut self, (x, y): (i32, i32), sheet: &Sheet) -> bool {
        let slop = sheet.ipx(HOLD_SLOP);
        match *self {
            Pointer::Held(x0, y0) if (x - x0).abs().max((y - y0).abs()) > slop => *self = Pointer::Free,
            Pointer::Unseen | Pointer::Opener => *self = Pointer::Held(x, y),
            Pointer::Held(..) | Pointer::Free => {}
        }
        *self == Pointer::Free
    }
}

/// Build the menu for an obj from the verb table. A ref that cannot be
/// quoted safely (a control character) gets no command verbs at all --
/// only internal actions survive.
pub fn build_menu(rules: &[Rule], ty: &str, refv: &str) -> Menu {
    let mut items = Vec::new();
    for r in rules_for(rules, ty) {
        if is_internal(&r.template) {
            items.push(MenuItem::new(&r.label, Action::Internal(r.template.clone())));
        } else if let Some(cmd) = expand(&r.template, refv) {
            items.push(MenuItem::new(&r.label, Action::Command(cmd)));
        }
    }
    Menu {
        ty: String::from(ty),
        refv: String::from(refv),
        items,
        sel: 0,
        top: 0,
        pointer: Pointer::Unseen,
    }
}

/// HALCYON-INSTRUMENT 14.9: the tile verb menu -- the program-provided
/// commands first (none registers yet: no `pill` mark is assumed built),
/// then the shell-owned Rename tile / Move to workspace / Restart / Close,
/// each an INTERNAL action the owner interprets (`tile <verb> <id>`), never
/// a shell command; unavailable ones disabled visibly. Restart is for a
/// retained tile (14.6: a distinct NEW process); Close is not for a tile
/// that is protected (6.5: the last of all); Rename and Move wait on the dialog
/// family (I-7) and the workspace mechanism (I-4). The title row carries
/// `tile` + the tile's name (a label, bounded by the painter's ellipsis).
pub fn tile_menu(id: u32, name: &str, closes: bool, retained: bool) -> Menu {
    let act = |verb: &str| {
        let mut a = String::from("tile ");
        a.push_str(verb);
        let _ = core::fmt::write(&mut a, format_args!(" {}", id));
        Action::Internal(a)
    };
    let mut restart = MenuItem::new("Restart", act("restart"));
    restart.enabled = retained;
    let mut close = MenuItem::new("Close", act("close"));
    close.enabled = closes;
    let mut rename = MenuItem::new("Rename tile\u{2026}", act("rename"));
    rename.enabled = false;
    rename.separator_before = true;
    let mut mv = MenuItem::new("Move to workspace\u{2026}", act("move"));
    mv.enabled = false;
    let items = alloc::vec![restart, close, rename, mv];
    let sel = items.iter().position(|i| i.enabled).unwrap_or(0);
    Menu {
        ty: String::from("tile"),
        refv: String::from(name),
        items,
        sel,
        top: 0,
        pointer: Pointer::Unseen,
    }
}

/// HALCYON-INSTRUMENT 14.1: the workspace list the brand mark opens -- one
/// row per workspace (`01`..), the active one selected, each an INTERNAL
/// action `workspace <n>` (1-based) the owner interprets. Width 160 is the
/// painter's minimum-width clamp's business; the title reads `Workspaces`.
pub fn workspace_menu(numbers: &[u8], active: u8) -> Menu {
    // S4: one row per LIVE NUMBER, labelled and actioned by that number. A
    // row used to be labelled by its position plus one, which is the same
    // value only while the set is dense.
    //
    // An empty list floors to [1] rather than producing zero rows: `sel`
    // below would underflow on `items.len() - 1`, and a list with no
    // workspaces cannot describe a running compositor anyway.
    let fallback = [1u8];
    let numbers = if numbers.is_empty() { &fallback[..] } else { numbers };
    let mut items = Vec::new();
    for &n in numbers {
        let mut label = String::new();
        let _ = core::fmt::write(&mut label, format_args!("{:02}", n as u32));
        let mut act = String::from("workspace ");
        let _ = core::fmt::write(&mut act, format_args!("{}", n as u32));
        items.push(MenuItem::new(&label, Action::Internal(act)));
    }
    Menu {
        ty: String::from("Workspaces"),
        refv: String::new(),
        sel: (active as usize).min(items.len() - 1),
        items,
        top: 0,
        pointer: Pointer::Unseen,
    }
}

/// A key on the menu surface.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum MenuKey {
    Up,
    Down,
    Home,
    End,
    Enter,
    None,
}

/// Map a KEY press on the menu surface (rune-first, then evdev code).
pub fn menu_key(code: u16, rune: u32, shift: bool) -> MenuKey {
    match crate::input::command_rune(rune, shift) {
        0x6b => MenuKey::Up,           // k
        0x6a => MenuKey::Down,         // j
        0x0d | 0x0a => MenuKey::Enter, // Enter
        _ => match code {
            103 => MenuKey::Up,
            108 => MenuKey::Down,
            102 => MenuKey::Home,
            107 => MenuKey::End,
            28 | 96 => MenuKey::Enter,
            _ => MenuKey::None,
        },
    }
}

impl Menu {
    /// A wheel delta (evdev REL_WHEEL: +1 = away from the user = up): the
    /// selection moves by it, clamped -- the window `menu_list` lays
    /// follows the selection, so a list taller than its surface scrolls.
    pub fn wheel(&mut self, delta: i32) {
        if self.items.is_empty() {
            return;
        }
        let last = self.items.len() - 1;
        self.sel = if delta > 0 {
            self.sel.saturating_sub(delta as usize)
        } else {
            self.sel
                .saturating_add(delta.unsigned_abs() as usize)
                .min(last)
        };
    }

    /// The pointer is at (x, y) of the w x h surface: an enabled item under it
    /// is selected (14.2). True when that changed the selection.
    pub fn point(&mut self, (x, y): (i32, i32), w: u32, h: u32, sheet: &Sheet, gs: &GlyphSource) -> bool {
        if !self.pointer.moved_to((x, y), sheet) {
            return false;
        }
        match item_at(self, x, y, w, h, sheet, gs) {
            Some(i) if i != self.sel && self.items.get(i).is_some_and(|it| it.enabled) => {
                self.sel = i;
                true
            }
            _ => false,
        }
    }

    /// The primary button went down at (x, y): the action of the item there,
    /// unless that is disabled or the pointer is held.
    pub fn press(&mut self, (x, y): (i32, i32), w: u32, h: u32, sheet: &Sheet, gs: &GlyphSource) -> Option<Action> {
        if self.pointer != Pointer::Free {
            return None;
        }
        let i = item_at(self, x, y, w, h, sheet, gs)?;
        self.items.get(i).filter(|it| it.enabled)?;
        self.sel = i;
        self.key(MenuKey::Enter)
    }

    /// Where on the display the menu is placed that was asked for at `at`, for
    /// an object whose top is `obj_y`. The compositor pushes it into the
    /// display; where the pointer is in it after that, it is held.
    pub fn place(&mut self, at: (u32, u32), obj_y: u32, (w, h): (u32, u32), display: (u32, u32), sheet: &Sheet) -> (u32, u32) {
        let to = (at.0, place_y(at.1, h, obj_y, display.1, sheet));
        if self.pointer == Pointer::Opener {
            // As the compositor routes a pointer to a menu: from its corner,
            // and one beside it to its edge.
            let within = |p: u32, corner: u32, size: u32, all: u32| {
                p.saturating_sub(corner.min(all.saturating_sub(size))).min(size.saturating_sub(1)) as i32
            };
            self.pointer = Pointer::Held(within(at.0, to.0, w, display.0), within(at.1, to.1, h, display.1));
        }
        to
    }

    /// Apply a key: Up/Down move the selection (clamped), skipping
    /// disabled items (14.2; a menu whose every item is disabled keeps
    /// its selection where it is); Home/End go to the first/last enabled;
    /// Enter yields the selected item's action -- None on an empty menu or
    /// a disabled selection (a disabled item is never activated).
    pub fn key(&mut self, k: MenuKey) -> Option<Action> {
        let enabled = |i: usize, items: &[MenuItem]| items.get(i).is_some_and(|it| it.enabled);
        match k {
            MenuKey::Up => {
                let mut i = self.sel;
                while i > 0 {
                    i -= 1;
                    if enabled(i, &self.items) {
                        self.sel = i;
                        break;
                    }
                }
                None
            }
            MenuKey::Down => {
                let mut i = self.sel;
                while i + 1 < self.items.len() {
                    i += 1;
                    if enabled(i, &self.items) {
                        self.sel = i;
                        break;
                    }
                }
                None
            }
            MenuKey::Home => {
                if let Some(i) = self.items.iter().position(|it| it.enabled) {
                    self.sel = i;
                }
                None
            }
            MenuKey::End => {
                if let Some(i) = self.items.iter().rposition(|it| it.enabled) {
                    self.sel = i;
                }
                None
            }
            MenuKey::Enter => self
                .items
                .get(self.sel)
                .filter(|i| i.enabled)
                .map(|i| i.action.clone()),
            MenuKey::None => None,
        }
    }
}

/// Menu metrics (Daylight: the tag bar's padding family; the menu is the
/// raised ground with the border stroke -- chrome, not content), LOGICAL:
/// the sheet scales them (HALCYON-SCALE 6).
pub const MENU_PAD_X: i32 = 8;
pub const MENU_PAD_Y: i32 = 4;
pub const MENU_MAX_W: i32 = 640;
/// 14.2: between an object and the menu above it.
const MENU_GAP: i32 = 4;
const ROW_PAD: i32 = 4;
const NO_VERBS: &str = "no verbs";

fn body_width(gs: &mut GlyphSource, sheet: &Sheet, s: &str) -> i32 {
    // The sub-pixel pen's width, so the menu measures what it paints
    // (HALCYON-TYPE 4.3; `push_body` shapes with the same call).
    let px = sheet.px(NAME_PX);
    run_width(gs, FACE_BODY, px, s.chars())
}

fn mono_width(gs: &GlyphSource, s: &str) -> i32 {
    let (cw, _, _) = gs.island_cell();
    cw * s.chars().count() as i32
}

fn row_h(gs: &GlyphSource, sheet: &Sheet) -> i32 {
    if sheet.profile == libhalcyon::instrument::Profile::Instrument {
        return sheet.ipx(INST_ROW_H);
    }
    let (_, ch, _) = gs.island_cell();
    ch + sheet.ipx(ROW_PAD)
}

/// The title row's height: the legacy one is an item row; the Instrument
/// one is 14.2's 24.
fn title_h(gs: &GlyphSource, sheet: &Sheet) -> i32 {
    if sheet.profile == libhalcyon::instrument::Profile::Instrument {
        return sheet.ipx(INST_TITLE_H);
    }
    row_h(gs, sheet)
}

/// A separator row's height under Instrument (14.2: 1 px with a 4 px
/// vertical margin either side); legacy menus have no separators.
fn sep_h(sheet: &Sheet) -> i32 {
    if sheet.profile == libhalcyon::instrument::Profile::Instrument {
        return sheet.hairline + 2 * sheet.ipx(INST_SEP_MARGIN);
    }
    0
}

// HALCYON-INSTRUMENT 14.2, the object verb menu in the round-2 look
// (logical): square; min-width 224, max-width 320, padding 4; the title
// row 24 tall, horizontal padding 10, Sans 500 11; items 28 tall, padding
// 10, Sans 13; the 2 px `amber` mark at y 6..22 of the focused row;
// separators 1 px with margin 4, inset 8.
const INST_MIN_W: i32 = 224;
const INST_MAX_W: i32 = 320;
const INST_PAD: i32 = 4;
const INST_PAD_X: i32 = 10;
const INST_TITLE_H: i32 = 24;
const INST_TITLE_PX: f32 = 11.0;
const INST_ROW_H: i32 = 28;
const INST_ITEM_PX: f32 = 13.0;
const INST_MARK_W: i32 = 2;
const INST_MARK_Y: i32 = 6;
const INST_MARK_H: i32 = 16;
const INST_SEP_MARGIN: i32 = 4;
const INST_SEP_INSET: i32 = 8;
/// The check of what is in force, and the column that it has in a menu with one (the picker's).
const INST_CHECK_W: i32 = 16;
const INST_CHECK_GAP: i32 = 10;
const INST_CHECK_PX: f32 = 12.0;

/// The menu's surface size for its content at the sheet's scale: the
/// widest of the title (type label + ref) and the items, padded; one row
/// per item (or the "no verbs" row) under the title row and its rule.
/// Capped at MENU_MAX_W (scaled) wide and at `max_h` tall (the display: the
/// compositor refuses a taller surface -- the H-3c round F3); past the cap
/// the item list scrolls (`menu_list`).
pub fn menu_size(m: &Menu, sheet: &Sheet, gs: &mut GlyphSource, max_h: u32) -> (u32, u32) {
    if sheet.profile == libhalcyon::instrument::Profile::Instrument {
        return menu_size_inst(m, sheet, gs, max_h);
    }
    let (cw, _, _) = gs.island_cell();
    let title_w = body_width(gs, sheet, &m.ty) + 2 * cw + mono_width(gs, &m.refv);
    let mut w = title_w;
    if m.items.is_empty() {
        w = w.max(mono_width(gs, NO_VERBS));
    }
    for it in m.items.iter() {
        w = w.max(mono_width(gs, &it.label));
    }
    let rows = 1 + m.items.len().max(1) as i32;
    let h = 2 * sheet.ipx(MENU_PAD_Y) + rows * row_h(gs, sheet) + sheet.hairline;
    let w = (w + 2 * sheet.ipx(MENU_PAD_X)).max(1) as u32;
    (
        w.min(sheet.ipx(MENU_MAX_W).max(1) as u32),
        (h.max(1) as u32).min(max_h.max(1)),
    )
}

/// How many item rows fit under the title row and its rule in `h`, and the
/// first item shown: the one shown last time, moved only as far as the
/// selection needs, so that the list stands still under the pointer.
pub fn item_window(m: &Menu, h: u32, sheet: &Sheet, gs: &GlyphSource) -> (usize, usize) {
    let fit = |first| items_from(m, first, h, sheet, gs);
    let mut first = m.top.min(m.sel);
    // While there are items above, no room is left below the last one.
    while first > 0 && first - 1 + fit(first - 1) >= m.items.len() {
        first -= 1;
    }
    while first + fit(first) <= m.sel {
        first += 1;
    }
    (first, fit(first))
}

/// How many items from `first` on have room in `h`, each with the rule above it; one at the least.
fn items_from(m: &Menu, first: usize, h: u32, sheet: &Sheet, gs: &GlyphSource) -> usize {
    let pad = if sheet.profile == libhalcyon::instrument::Profile::Instrument {
        INST_PAD
    } else {
        MENU_PAD_Y
    };
    let mut room = h as i32 - 2 * sheet.ipx(pad) - sheet.hairline - title_h(gs, sheet);
    let mut n = 0;
    for it in m.items.iter().skip(first) {
        room -= row_h(gs, sheet);
        if it.separator_before && n > 0 {
            room -= sep_h(sheet);
        }
        if room < 0 {
            break;
        }
        n += 1;
    }
    n.max(1)
}

/// The item rows in view from item `first` on: each item and the top of its
/// row, below the rule that separates it. The painters draw from it and the
/// pointer is looked up in it.
fn item_rows(m: &Menu, first: usize, h: u32, sheet: &Sheet, gs: &GlyphSource) -> Vec<(usize, i32)> {
    let pad = if sheet.profile == libhalcyon::instrument::Profile::Instrument {
        INST_PAD
    } else {
        MENU_PAD_Y
    };
    let mut y = sheet.ipx(pad) + title_h(gs, sheet) + sheet.hairline;
    let fit = items_from(m, first, h, sheet, gs);
    let mut out = Vec::new();
    for (i, it) in m.items.iter().enumerate().skip(first).take(fit) {
        if it.separator_before && i > first {
            y += sep_h(sheet);
        }
        out.push((i, y));
        y += row_h(gs, sheet);
    }
    out
}

/// The item whose row was painted at (x, y) of the w x h surface: the keyboard
/// or the wheel may have moved the selection, and with it the window, since.
pub fn item_at(m: &Menu, x: i32, y: i32, w: u32, h: u32, sheet: &Sheet, gs: &GlyphSource) -> Option<usize> {
    let side = if sheet.profile == libhalcyon::instrument::Profile::Instrument {
        sheet.ipx(INST_PAD)
    } else {
        sheet.hairline
    };
    if x < side || x >= w as i32 - side || y >= h as i32 - sheet.hairline {
        return None;
    }
    let rh = row_h(gs, sheet);
    let rows = item_rows(m, m.top, h, sheet, gs);
    rows.into_iter().find(|&(_, top)| (top..top + rh).contains(&y)).map(|(i, _)| i)
}

/// The top of a menu `h` tall that was asked for at `y`, for an object whose
/// top is `obj_y`: there when it fits, else above the object (14.2). Pushed up
/// from the display's end it would cover the pointer that opened it. Where
/// neither fits it is left to the compositor, which does push it up.
fn place_y(y: u32, h: u32, obj_y: u32, display_h: u32, sheet: &Sheet) -> u32 {
    if y.saturating_add(h) <= display_h {
        return y;
    }
    let gap = sheet.ipx(MENU_GAP).max(0) as u32;
    obj_y.checked_sub(h.saturating_add(gap)).unwrap_or(y)
}

/// 14.2: the Instrument menu's surface size -- the widest of the title and
/// the items in their faces plus the padding, clamped to [224, 320]; the
/// title row, its rule, one row per item (or the "no verbs" row), the
/// separators, the padding; capped at `max_h`.
fn menu_size_inst(m: &Menu, sheet: &Sheet, gs: &mut GlyphSource, max_h: u32) -> (u32, u32) {
    let tpx = sheet.px(INST_TITLE_PX);
    let ipx = sheet.px(INST_ITEM_PX);
    let (title_face, item_face) = (sheet.face_medium, sheet.face_body);
    let mut w = run_width(gs, title_face, tpx, m.ty.chars())
        + sheet.ipx(INST_PAD_X)
        + run_width(gs, title_face, tpx, m.refv.chars());
    if m.items.is_empty() {
        w = w.max(run_width(gs, item_face, ipx, NO_VERBS.chars()));
    }
    for it in m.items.iter() {
        w = w.max(run_width(gs, item_face, ipx, it.label.chars()) + check_w(m, sheet));
    }
    let w = (w + 2 * sheet.ipx(INST_PAD_X) + 2 * sheet.ipx(INST_PAD))
        .clamp(sheet.ipx(INST_MIN_W), sheet.ipx(INST_MAX_W))
        .max(1) as u32;
    let seps = m.items.iter().filter(|i| i.separator_before).count() as i32;
    let h = 2 * sheet.ipx(INST_PAD)
        + title_h(gs, sheet)
        + sheet.hairline
        + m.items.len().max(1) as i32 * row_h(gs, sheet)
        + seps * sep_h(sheet);
    (w, (h.max(1) as u32).min(max_h.max(1)))
}

/// What the checks take of a menu's rows: nothing where no item has one.
fn check_w(m: &Menu, sheet: &Sheet) -> i32 {
    if m.items.iter().any(|it| it.checked) {
        sheet.ipx(INST_CHECK_GAP) + sheet.ipx(INST_CHECK_W)
    } else {
        0
    }
}

fn push_body(
    cart: &mut Cartoon,
    gs: &mut GlyphSource,
    sheet: &Sheet,
    x: i32,
    baseline: i32,
    color: u32,
    s: &str,
) -> i32 {
    let px = sheet.px(NAME_PX);
    let (refs, adv) = gs.shape_run(FACE_BODY, px, s.chars());
    if !refs.is_empty() {
        cart.push_glyphs(gs.gen(), x, baseline, color, &refs);
    }
    adv
}

fn push_mono(
    cart: &mut Cartoon,
    gs: &mut GlyphSource,
    sheet: &Sheet,
    x: i32,
    baseline: i32,
    color: u32,
    s: &str,
) {
    // FACE_MONO refuses a phase (a fixed cell has none), so this is the
    // whole-cell run it always was -- routed through the one shaper so
    // there is a single place the pen lives.
    let (refs, _) = gs.shape_run(FACE_MONO, sheet.mono_island_px, s.chars());
    if !refs.is_empty() {
        cart.push_glyphs(gs.gen(), x, baseline, color, &refs);
    }
}

/// The menu display list for a w x h surface at the sheet's scale: raised
/// ground, the hairline border stroke, the title row (type in the
/// proportional face, muted; the resolved ref in monospace, full ink), a
/// rule, then the items in monospace -- the selected one on a `header`
/// band.
pub fn menu_list(m: &Menu, w: u32, h: u32, sheet: &Sheet, gs: &mut GlyphSource) -> Cartoon {
    // The source follows the sheet in force at every painter entry (r2 A-F2).
    gs.set_kerning(sheet.kerning);
    if sheet.profile == libhalcyon::instrument::Profile::Instrument {
        return menu_list_inst(m, w, h, sheet, gs);
    }
    let d = &sheet.theme;
    let mut cart = Cartoon::new();
    if w == 0 || h == 0 {
        return cart;
    }
    cart.ops.push(Op::Clear { color: d.raised });
    let (wi, hi) = (w as i32, h as i32);
    let hair = sheet.hairline;
    let hu = hair as u32;
    for r in [
        (0, 0, w, hu),
        (0, (hi - hair).max(0), w, hu),
        (0, 0, hu, h),
        ((wi - hair).max(0), 0, hu, h),
    ] {
        cart.ops.push(Op::Rect {
            x: r.0,
            y: r.1,
            w: r.2,
            h: r.3,
            color: d.border,
        });
    }
    let (cw, _, mono_base) = gs.island_cell();
    let rh = row_h(gs, sheet);
    let (pad_x, pad_y, row_pad) = (
        sheet.ipx(MENU_PAD_X),
        sheet.ipx(MENU_PAD_Y),
        sheet.ipx(ROW_PAD),
    );
    let body_asc = gs
        .line_metrics(FACE_BODY, sheet.px(NAME_PX))
        .map(|lm| lm.ascent)
        .unwrap_or(8);
    let mut y = pad_y;
    // Title: "<type>  <ref>".
    let mut x = pad_x;
    x += push_body(
        &mut cart,
        gs,
        sheet,
        x,
        y + row_pad / 2 + body_asc,
        d.fg_muted,
        &m.ty,
    );
    x += 2 * cw;
    push_mono(&mut cart, gs, sheet, x, y + row_pad / 2 + mono_base, d.fg, &m.refv);
    y += rh;
    cart.ops.push(Op::Rect {
        x: hair,
        y,
        w: (wi - 2 * hair).max(0) as u32,
        h: hu,
        color: d.border,
    });
    y += hair;
    if m.items.is_empty() {
        push_mono(
            &mut cart,
            gs,
            sheet,
            pad_x,
            y + row_pad / 2 + mono_base,
            d.fg_muted,
            NO_VERBS,
        );
        return cart;
    }
    for (i, y) in item_rows(m, item_window(m, h, sheet, gs).0, h, sheet, gs) {
        let it = &m.items[i];
        if i == m.sel {
            cart.ops.push(Op::Rect {
                x: hair,
                y,
                w: (wi - 2 * hair).max(0) as u32,
                h: rh as u32,
                color: d.header,
            });
        }
        let ink = match it.action {
            Action::Command(_) if it.enabled => d.fg,
            _ => d.fg_dim,
        };
        push_mono(
            &mut cart,
            gs,
            sheet,
            pad_x,
            y + row_pad / 2 + mono_base,
            ink,
            &it.label,
        );
    }
    cart
}

/// 14.2: the Instrument menu's display list -- `pane` ground, a 1 px
/// `structure` border; the title row (`tile` + the label in Sans 11
/// `text`), a 1 px `separator` rule; items in Sans 13: `text`, or `dim`
/// when disabled (no fill, no mark); the selected row on `hover` with the
/// 2 px `amber` mark at y 6..22; a disabled selection paints nothing (the
/// keyboard never rests on one). Separators 1 px `separator`, margin 4,
/// inset 8. The list window follows the selection (`item_window`).
fn menu_list_inst(m: &Menu, w: u32, h: u32, sheet: &Sheet, gs: &mut GlyphSource) -> Cartoon {
    let i = &sheet.inst;
    let mut cart = Cartoon::new();
    if w == 0 || h == 0 {
        return cart;
    }
    cart.ops.push(Op::Clear { color: i.pane });
    let (wi, hi) = (w as i32, h as i32);
    let hair = sheet.hairline;
    let hu = hair as u32;
    for r in [
        (0, 0, w, hu),
        (0, (hi - hair).max(0), w, hu),
        (0, 0, hu, h),
        ((wi - hair).max(0), 0, hu, h),
    ] {
        cart.ops.push(Op::Rect {
            x: r.0,
            y: r.1,
            w: r.2,
            h: r.3,
            color: i.structure,
        });
    }
    let gen = gs.gen();
    let (pad, pad_x) = (sheet.ipx(INST_PAD), sheet.ipx(INST_PAD_X));
    let (tpx, ipx) = (sheet.px(INST_TITLE_PX), sheet.px(INST_ITEM_PX));
    // 14.2: the title row Sans 500 11, the items Sans 400 13 -- the
    // sheet's `face_medium` / `face_body` (since I-5).
    let (title_face, item_face) = (sheet.face_medium, sheet.face_body);
    let th = title_h(gs, sheet);
    let rh = row_h(gs, sheet);
    let centre = |gs: &mut GlyphSource, face: u8, px: f32, rows: i32| -> i32 {
        let (asc, desc) = gs
            .line_metrics(face, px)
            .map(|lm| (lm.ascent, lm.descent))
            .unwrap_or((8, 2));
        (rows - (asc + desc)) / 2 + asc
    };
    let mut y = pad;
    // The title: the type, then the label.
    let mut x = pad + pad_x;
    let (refs, adv) = gs.shape_run(title_face, tpx, m.ty.chars());
    let tbase = y + centre(gs, title_face, tpx, th);
    if !refs.is_empty() {
        cart.push_glyphs(gen, x, tbase, i.secondary, &refs);
    }
    x += adv + pad_x;
    let avail = wi - pad - pad_x - x;
    if avail > 0 && !m.refv.is_empty() {
        let label = crate::chrome::fit_end_pub(gs, title_face, tpx, &m.refv, avail);
        let (refs, _) = gs.shape_run(title_face, tpx, label.chars());
        if !refs.is_empty() {
            cart.push_glyphs(gen, x, tbase, i.text, &refs);
        }
    }
    y += th;
    cart.ops.push(Op::Rect {
        x: hair,
        y,
        w: (wi - 2 * hair).max(0) as u32,
        h: hu,
        color: i.separator,
    });
    y += hair;
    if m.items.is_empty() {
        let (refs, _) = gs.shape_run(item_face, ipx, NO_VERBS.chars());
        if !refs.is_empty() {
            let base = y + centre(gs, item_face, ipx, rh);
            cart.push_glyphs(gen, pad + pad_x, base, i.dim, &refs);
        }
        return cart;
    }
    let rows = item_rows(m, item_window(m, h, sheet, gs).0, h, sheet, gs);
    let first = rows.first().map_or(0, |r| r.0);
    for (idx, y) in rows {
        let it = &m.items[idx];
        if it.separator_before && idx > first {
            let margin = sheet.ipx(INST_SEP_MARGIN);
            let inset = sheet.ipx(INST_SEP_INSET);
            cart.ops.push(Op::Rect {
                x: pad + inset,
                y: y - sep_h(sheet) + margin,
                w: (wi - 2 * pad - 2 * inset).max(0) as u32,
                h: hu,
                color: i.separator,
            });
        }
        if idx == m.sel && it.enabled {
            cart.ops.push(Op::Rect {
                x: pad,
                y,
                w: (wi - 2 * pad).max(0) as u32,
                h: rh as u32,
                color: i.hover,
            });
            cart.ops.push(Op::Rect {
                x: pad,
                y: y + sheet.ipx(INST_MARK_Y),
                w: sheet.ipx(INST_MARK_W).max(1) as u32,
                h: sheet.ipx(INST_MARK_H).max(1) as u32,
                color: i.amber,
            });
        }
        let room = wi - 2 * (pad + pad_x) - check_w(m, sheet);
        let cut = run_width(gs, item_face, ipx, it.label.chars()) > room;
        let cut = cut.then(|| crate::chrome::fit_end_pub(gs, item_face, ipx, &it.label, room));
        let (refs, _) = gs.shape_run(item_face, ipx, cut.as_deref().unwrap_or(&it.label).chars());
        if !refs.is_empty() {
            let base = y + centre(gs, item_face, ipx, rh);
            let ink = if it.enabled { i.text } else { i.dim };
            cart.push_glyphs(gen, pad + pad_x, base, ink, &refs);
        }
        if it.checked {
            let cpx = sheet.px(INST_CHECK_PX);
            let (refs, _) = gs.shape_run(sheet.face_mono_text, cpx, "\u{2713}".chars());
            if !refs.is_empty() {
                let base = y + centre(gs, sheet.face_mono_text, cpx, rh);
                cart.push_glyphs(gen, wi - pad - pad_x - sheet.ipx(INST_CHECK_W), base, i.amber, &refs);
            }
        }
    }
    cart
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::layout::{daylight_sheet, layout_block};
    use crate::select::Stamp;

    fn sheet() -> Sheet {
        daylight_sheet(100)
    }
    use beacon::verbs::parse;
    use beacon::wire::{self, Op as BOp};

    fn corpus() -> Transcript {
        let mut t = Transcript::new(libhalcyon::theme::daylight_palette());
        let mut buf = Vec::new();
        wire::open(&mut buf, BOp::Zone, &[("k", "prompt")]);
        buf.extend_from_slice(b"$ ls /lib\n");
        wire::close(&mut buf, BOp::Zone);
        wire::open(&mut buf, BOp::Zone, &[("k", "output")]);
        wire::open(
            &mut buf,
            BOp::Obj,
            &[("type", "path"), ("ref", "/lib/aurora")],
        );
        buf.extend_from_slice(b"aurora");
        wire::close(&mut buf, BOp::Obj);
        buf.extend_from_slice(b"  ");
        wire::open(&mut buf, BOp::Obj, &[("type", "path"), ("ref", "/lib/ndb")]);
        buf.extend_from_slice(b"ndb");
        wire::close(&mut buf, BOp::Obj);
        buf.extend_from_slice(b"\nplain line\n");
        wire::open(&mut buf, BOp::Table, &[("cols", "lr"), ("hdr", "0")]);
        wire::open(&mut buf, BOp::Row, &[]);
        wire::open(&mut buf, BOp::Cell, &[]);
        wire::open(&mut buf, BOp::Obj, &[("type", "pid"), ("ref", "42")]);
        buf.extend_from_slice(b"42");
        wire::close(&mut buf, BOp::Obj);
        wire::close(&mut buf, BOp::Cell);
        wire::open(&mut buf, BOp::Cell, &[]);
        buf.extend_from_slice(b"ut");
        wire::close(&mut buf, BOp::Cell);
        wire::close(&mut buf, BOp::Row);
        buf.extend_from_slice(b"\n");
        wire::close(&mut buf, BOp::Table);
        wire::close(&mut buf, BOp::Zone);
        t.feed(&buf);
        t
    }

    #[test]
    fn runs_are_per_obj_index_in_cell_order() {
        let t = corpus();
        let flat = Rows::of(&t, 0);
        // rows: "$ ls /lib", "aurora  ndb", "plain line", the table row.
        assert_eq!(flat.len(), 4);
        let r = runs_on_row(&t, flat.get(&t, 1).unwrap());
        assert_eq!(r.len(), 2);
        assert_ne!(r[0], r[1], "an obj index is minted per frame");
        assert_eq!(
            obj_of(&t, flat.get(&t, 1).unwrap().block, r[0]),
            Some(("path", "/lib/aurora"))
        );
        assert_eq!(
            obj_of(&t, flat.get(&t, 1).unwrap().block, r[1]),
            Some(("path", "/lib/ndb"))
        );
        assert!(
            runs_on_row(&t, flat.get(&t, 2).unwrap()).is_empty(),
            "a plain line has no runs"
        );
        let tr = runs_on_row(&t, flat.get(&t, 3).unwrap());
        assert_eq!(tr.len(), 1, "the table row's obj cell is one run");
        assert_eq!(obj_of(&t, flat.get(&t, 3).unwrap().block, tr[0]), Some(("pid", "42")));
        assert_eq!(
            obj_of(&t, flat.get(&t, 3).unwrap().block, 0),
            None,
            "0 is the no-obj sentinel"
        );
    }

    #[test]
    fn stepping_crosses_rows_both_ways() {
        let t = corpus();
        let flat = Rows::of(&t, 0);
        let (r1, a) =
            step_run(&t, &flat, 0, None, true).expect("first run forward from the prompt row");
        assert_eq!(r1, 1);
        let (r2, b) = step_run(&t, &flat, r1, Some(a), true).unwrap();
        assert_eq!((r2, b == a), (1, false), "the second run on the same row");
        let (r3, c) = step_run(&t, &flat, r2, Some(b), true).unwrap();
        assert_eq!(r3, 3, "then the table row's run, skipping the plain line");
        assert_eq!(
            step_run(&t, &flat, r3, Some(c), true),
            None,
            "nothing past the last run"
        );
        assert_eq!(
            step_run(&t, &flat, r3, Some(c), false),
            Some((1, b)),
            "back lands on the LAST run of the previous obj row"
        );
        assert_eq!(step_run(&t, &flat, 1, Some(b), false), Some((1, a)));
        assert_eq!(step_run(&t, &flat, 1, Some(a), false), None);
        assert_eq!(
            step_run(&t, &flat, 3, None, false),
            Some((1, b)),
            "no run selected: back skips the row and lands on the previous obj row's last run"
        );
        assert_eq!(
            step_run(&t, &flat, 2, None, true),
            Some((3, c)),
            "forward from a plain row finds the next obj row"
        );
    }

    #[test]
    fn run_rect_and_hit_agree_on_the_laid_geometry() {
        let t = corpus();
        let flat = Rows::of(&t, 0);
        let b = &t.frozen_blocks()[flat.get(&t, 1).unwrap().block];
        let sheet = daylight_sheet(100);
        let mut gs = GlyphSource::new_vendored(64);
        let laid = layout_block(b, 800, &sheet, &mut gs);
        let runs = runs_on_row(&t, flat.get(&t, 1).unwrap());
        let (x, y, w, h) =
            run_rect(&laid, flat.get(&t, 1).unwrap().item, flat.get(&t, 1).unwrap().row, runs[1]).expect("ndb laid");
        assert!(w > 0 && h > 0);
        let hit = hit_run(&laid, x + w / 2, y + h / 2);
        assert_eq!(
            hit,
            Some((flat.get(&t, 1).unwrap().item, flat.get(&t, 1).unwrap().row, runs[1])),
            "the rect's centre hits its own run"
        );
        let (ax, _, aw, _) = run_rect(&laid, flat.get(&t, 1).unwrap().item, flat.get(&t, 1).unwrap().row, runs[0]).unwrap();
        assert!(ax + aw <= x, "aurora lies left of ndb");
        assert_eq!(
            hit_run(&laid, x - 1, y + h / 2),
            None,
            "the padding between runs hits nothing"
        );
    }

    /// A `pre` is one row of the selection, and each object in it is met on the line it is on.
    #[test]
    fn the_objects_in_a_pre_are_stepped_and_placed_line_by_line() {
        let mut t = Transcript::new(libhalcyon::theme::daylight_palette());
        let mut b = Vec::new();
        let obj = |b: &mut Vec<u8>, text: &str| {
            wire::open(b, BOp::Obj, &[("type", "path"), ("ref", text)]);
            b.extend_from_slice(text.as_bytes());
            wire::close(b, BOp::Obj);
        };
        wire::open(&mut b, BOp::Zone, &[("k", "output")]);
        b.extend_from_slice(b"before\n");
        wire::open(&mut b, BOp::Pre, &[]);
        b.extend_from_slice(b"+-- none\n| ");
        obj(&mut b, "one");
        b.extend_from_slice(b"  ");
        obj(&mut b, "two");
        b.extend_from_slice(b"\n| ");
        b.extend_from_slice("far ".repeat(60).as_bytes());
        obj(&mut b, "three");
        b.extend_from_slice(b"\n");
        wire::close(&mut b, BOp::Pre);
        b.extend_from_slice(b"after ");
        obj(&mut b, "four");
        b.extend_from_slice(b"\n");
        wire::close(&mut b, BOp::Zone);
        t.feed(&b);
        let flat = Rows::of(&t, 0);
        let pre = (0..flat.len()).find(|&i| {
            let fr = flat.get(&t, i).unwrap();
            matches!(block_of(&t, fr.block).unwrap().items[fr.item], Item::Pre(_))
        });
        let pre = pre.expect("premise: the `pre` is a row");
        let named = |at: (usize, u16)| obj_of(&t, flat.get(&t, at.0).unwrap().block, at.1).unwrap().1;
        for forward in [true, false] {
            let (mut at, mut met) = ((if forward { 0 } else { flat.len() - 1 }, None), Vec::new());
            while let Some((row, o)) = step_run(&t, &flat, at.0, at.1, forward) {
                met.push((row, named((row, o))));
                at = (row, Some(o));
            }
            let mut all = alloc::vec![(pre, "one"), (pre, "two"), (pre, "three"), (pre + 1, "four")];
            if !forward {
                all.pop();
                all.reverse();
            }
            assert_eq!(met, all, "forward: {forward}");
        }
        let mut gs = GlyphSource::new_vendored(64);
        let fr = flat.get(&t, pre).unwrap();
        let laid = layout_block(block_of(&t, fr.block).unwrap(), 400, &sheet(), &mut gs);
        let line_y = |li: usize| laid.lines.iter().find(|l| (l.src_item, l.src_row) == (fr.item, li)).unwrap().y;
        let mut x_before = 0;
        for (o, line) in runs_on_row(&t, fr).into_iter().zip([1, 1, 2]) {
            let at = run_line(&t, fr, o);
            assert_eq!((at.block, at.item, at.row), (fr.block, fr.item, line));
            let (x, y, w, h) = run_rect(&laid, at.item, at.row, o).expect("it has a place");
            assert_eq!(y, line_y(line));
            if line == 1 {
                assert!(x > x_before && w > 0);
                assert_eq!(hit_run(&laid, x + w / 2, y + h / 2), Some((at.item, at.row, o)), "the mouse finds the same run");
                x_before = x;
            } else {
                assert_eq!((x, w), (400, 0), "right of the tile: at its edge");
            }
        }
        let other = flat.get(&t, pre + 1).unwrap();
        assert_eq!(run_line(&t, other, runs_on_row(&t, other)[0]), other, "a run elsewhere is on its row");
        // Enter opens the menu of a run that is marked, or on a row of its own.
        let act = |fr: FlatRow, cur| {
            let mut sel = Sel::at(0, Stamp::default());
            sel.obj = cur;
            run_to_act(&t, fr, &sel, || runs_on_row(&t, fr))
        };
        let (in_pre, after) = (runs_on_row(&t, fr), runs_on_row(&t, other));
        assert_eq!(act(fr, None), Some((in_pre[0], false)), "the first run of a `pre` is marked before it is acted on");
        assert_eq!(act(fr, Some(in_pre[1])), Some((in_pre[1], true)));
        assert_eq!(act(other, None), Some((after[0], true)));
        assert_eq!(act(flat.get(&t, 0).unwrap(), None), None, "no run on the row");
    }

    /// The list takes a marked run away: Enter marks the first of the row that the cursor is on
    /// now, whatever the row, and the next one opens its menu. A row that was gone to is chosen.
    #[test]
    fn enter_after_a_lost_run_marks_before_it_acts() {
        let mut t = Transcript::new(libhalcyon::theme::daylight_palette());
        let mut b = Vec::new();
        wire::open(&mut b, BOp::Zone, &[("k", "output")]);
        for r in ["one", "two"] {
            wire::open(&mut b, BOp::Obj, &[("type", "path"), ("ref", r)]);
            b.extend_from_slice(r.as_bytes());
            wire::close(&mut b, BOp::Obj);
            b.extend_from_slice(b" ");
        }
        b.extend_from_slice(b"\n");
        wire::close(&mut b, BOp::Zone);
        t.feed(&b);
        let flat = Rows::of(&t, 0);
        let row = (0..flat.len()).find(|&i| runs_on_row(&t, flat.get(&t, i).unwrap()).len() == 2).expect("premise: two on a row");
        let fr = flat.get(&t, row).unwrap();
        let runs = runs_on_row(&t, fr);
        let act = |sel: &Sel| run_to_act(&t, fr, sel, || runs_on_row(&t, fr));
        let mut sel = Sel::at(row, Stamp::default());
        assert_eq!(act(&sel), Some((runs[0], true)), "nothing was marked: the row's first");
        sel.pick(flat.len() + 3, runs[1]);
        assert_eq!(act(&sel), Some((runs[1], true)));
        sel.clamp(flat.len());
        assert_eq!(act(&sel), Some((runs[0], false)), "not the one that was marked");
        sel.pick(row, runs[0]);
        assert_eq!(act(&sel), Some((runs[0], true)));
        sel.pick(flat.len() + 3, runs[1]);
        sel.clamp(flat.len());
        sel.go(row);
        assert_eq!(act(&sel), Some((runs[0], true)), "the row is chosen anew");
    }

    #[test]
    fn a_menu_opens_on_the_surface() {
        assert_eq!(under_run(40, 20, 800), 60, "under its run");
        assert_eq!((under_run(-900, 20, 800), under_run(790, 20, 800), under_run(5000, 20, 800)), (0, 800, 800));
        assert_eq!((under_run(i32::MAX, 20, 800), under_run(5, 5, -1)), (800, 0));
    }

    /// An object inside another splits its cells in two. Stepping meets each once and goes on.
    #[test]
    fn an_object_inside_another_does_not_hold_the_step() {
        let mut t = Transcript::new(libhalcyon::theme::daylight_palette());
        let mut b = Vec::new();
        let open = |b: &mut Vec<u8>, r: &str| wire::open(b, BOp::Obj, &[("type", "path"), ("ref", r)]);
        wire::open(&mut b, BOp::Zone, &[("k", "output")]);
        open(&mut b, "outer");
        b.extend_from_slice(b"a ");
        open(&mut b, "inner");
        b.extend_from_slice(b"b");
        wire::close(&mut b, BOp::Obj);
        b.extend_from_slice(b" c");
        wire::close(&mut b, BOp::Obj);
        b.extend_from_slice(b"\n");
        open(&mut b, "next");
        b.extend_from_slice(b"d");
        wire::close(&mut b, BOp::Obj);
        b.extend_from_slice(b"\n");
        wire::close(&mut b, BOp::Zone);
        t.feed(&b);
        let flat = Rows::of(&t, 0);
        for (forward, all) in [(true, ["outer", "inner", "next"]), (false, ["next", "inner", "outer"])] {
            let end = flat.len() - 1;
            let mut at = if forward { (0, None) } else { (end, Some(runs_on_row(&t, flat.get(&t, end).unwrap())[0])) };
            let mut met = Vec::new();
            if let (row, Some(o)) = at {
                met.push(obj_of(&t, flat.get(&t, row).unwrap().block, o).unwrap().1);
            }
            while let (true, Some((row, o))) = (met.len() < 9, step_run(&t, &flat, at.0, at.1, forward)) {
                met.push(obj_of(&t, flat.get(&t, row).unwrap().block, o).unwrap().1);
                at = (row, Some(o));
            }
            assert_eq!(met, all, "forward: {forward}");
        }
    }

    /// The cursor can be on an object that is right of the tile: it is at the edge, on its own row.
    #[test]
    fn an_object_right_of_the_tile_is_at_its_edge() {
        let mut t = Transcript::new(libhalcyon::theme::daylight_palette());
        let mut b = Vec::new();
        wire::open(&mut b, BOp::Zone, &[("k", "output")]);
        wire::open(&mut b, BOp::Table, &[("cols", "ll")]);
        for first in ["short", "a much longer cell, which keeps the second column away from the first"] {
            wire::open(&mut b, BOp::Row, &[]);
            wire::open(&mut b, BOp::Cell, &[]);
            b.extend_from_slice(first.as_bytes());
            wire::close(&mut b, BOp::Cell);
            wire::open(&mut b, BOp::Cell, &[]);
            wire::open(&mut b, BOp::Obj, &[("type", "path"), ("ref", first)]);
            b.extend_from_slice(b"there");
            wire::close(&mut b, BOp::Obj);
            wire::close(&mut b, BOp::Cell);
            wire::close(&mut b, BOp::Row);
            b.extend_from_slice(b"\n");
        }
        wire::close(&mut b, BOp::Table);
        wire::close(&mut b, BOp::Zone);
        t.feed(&b);
        let flat = Rows::of(&t, 0);
        let mut gs = GlyphSource::new_vendored(64);
        for (i, width) in [(0, 200), (1, 200), (0, 900), (1, 900)] {
            let fr = flat.get(&t, i).unwrap();
            let run = runs_on_row(&t, fr)[0];
            let laid = layout_block(&t.frozen_blocks()[fr.block], width, &sheet(), &mut gs);
            let (x, y, w, h) = run_rect(&laid, fr.item, fr.row, run).expect("it has a place");
            let line = laid.lines.iter().find(|l| (l.src_item, l.src_row) == (fr.item, fr.row)).unwrap();
            assert_eq!((y, h), (line.y, line.h));
            assert!(if width == 200 { (x, w) == (200, 0) } else { x + w < 900 && w > 0 }, "row {i} of {width}: {x}, {w}");
            assert_eq!(run_rect(&laid, fr.item, fr.row + 7, run), None, "a row that is not there has none");
        }
    }

    /// A menu, a dialog and the help are measured without a glyph of them in the store, so one that is
    /// full does not make them narrow.
    #[test]
    fn a_full_store_does_not_change_what_a_surface_measures() {
        use crate::{dialog, help};
        let instrument = crate::layout::sheet_for(
            &libhalcyon::instrument::Bundle::builtin(libhalcyon::instrument::Profile::Instrument),
            100,
            crate::layout::TEST_DISPLAY_W,
        );
        let menu = tile_menu(7, "renderer.rs", true, true);
        let h = help::Help::from_chords("super+h split-h\nsuper+t picker\n");
        crate::short::without_spare(|| {
            for s in [sheet(), instrument] {
                let sizes = |full: bool| {
                    let mut gs = GlyphSource::new_vendored(512);
                    while full && !gs.crowded() {
                        let cp = 0x4E00 + gs.packer.store.glyphs.len() as u32;
                        let _ = gs.glyph(FACE_BODY, 64.0, char::from_u32(cp).unwrap());
                    }
                    let held = gs.packer.store.glyphs.len();
                    let d = dialog::Dialog::close_running("transcript", "a program with a long name");
                    let all = [
                        menu_size(&menu, &s, &mut gs, 900),
                        dialog::dialog_size(&d, &s, 1440, 900, &mut gs),
                        help::help_size(&h, &s, 1440, 900, &mut gs),
                    ];
                    assert_eq!(gs.packer.store.glyphs.len(), held, "nothing is packed to measure");
                    all
                };
                assert_eq!(sizes(true), sizes(false));
            }
        });
    }

    #[test]
    fn menu_shows_the_resolved_ref_and_the_typed_verbs() {
        let rules = parse(
            "path ls ls -l {}\npath cat cat {}\npid kill kill {}\npath t #wedge 10\n",
            true,
        );
        let m = build_menu(&rules, "path", "/lib/o'k");
        assert_eq!(m.refv, "/lib/o'k", "the ref is displayed verbatim");
        let labels: Vec<&str> = m.items.iter().map(|i| i.label.as_str()).collect();
        assert_eq!(labels, ["ls", "cat", "t"]);
        assert_eq!(
            m.items[0].action,
            Action::Command(String::from("ls -l '/lib/o''k'"))
        );
        assert_eq!(
            m.items[2].action,
            Action::Internal(String::from("#wedge 10"))
        );
        let none = build_menu(&rules, "commit", "abc");
        assert!(none.items.is_empty());
        let unsafe_ref = build_menu(&rules, "path", "a\nb");
        assert_eq!(
            unsafe_ref.items.len(),
            1,
            "only the internal action survives an unquotable ref"
        );
    }

    #[test]
    fn keys_move_clamped_and_enter_chooses() {
        let rules = parse("path ls ls {}\npath cat cat {}\n", false);
        let mut m = build_menu(&rules, "path", "/x");
        assert_eq!(m.key(menu_key(0, 0x6b, false)), None);
        assert_eq!(m.sel, 0, "up at the top stays");
        m.key(menu_key(108, 0, false));
        m.key(menu_key(108, 0, false));
        assert_eq!(m.sel, 1, "down clamps at the last item");
        assert_eq!(
            m.key(menu_key(28, 0x0d, false)),
            Some(Action::Command(String::from("cat '/x'")))
        );
        assert_eq!(menu_key(30, 0x61, false), MenuKey::None);
        let mut empty = build_menu(&rules, "pid", "1");
        assert_eq!(empty.key(MenuKey::Enter), None);
    }

    #[test]
    fn list_is_raised_ground_with_a_border_and_grows_with_items() {
        let rules = parse("path ls ls {}\npath cat cat {}\n", false);
        let m = build_menu(&rules, "path", "/lib/aurora/config");
        let mut gs = GlyphSource::new_vendored(64);
        let (w, h) = menu_size(&m, &sheet(), &mut gs, 800);
        assert!(w > 40 && h > 20, "{}x{}", w, h);
        let (w0, h0) = menu_size(&build_menu(&rules, "pid", "1"), &sheet(), &mut gs, 800);
        assert!(
            h0 < h,
            "no verbs = one placeholder row; two verbs = two rows"
        );
        assert!(w0 > 0);
        let c = menu_list(&m, w, h, &sheet(), &mut gs);
        assert!(
            matches!(c.ops[0], Op::Clear { color: 0xFFBDB0A0 }),
            "raised ground"
        );
        assert!(
            matches!(
                c.ops[1],
                Op::Rect {
                    y: 0,
                    h: 1,
                    color: 0xFFA89880,
                    ..
                }
            ),
            "border stroke"
        );
        assert!(
            c.ops.iter().any(|o| matches!(
                o,
                Op::Rect {
                    color: 0xFFCEC4B6,
                    ..
                }
            )),
            "the selected item's header band"
        );
        assert!(
            c.ops
                .iter()
                .filter(|o| matches!(o, Op::Glyphs { .. }))
                .count()
                >= 4,
            "type + ref + two labels"
        );
        assert!(menu_list(&m, 0, 0, &sheet(), &mut gs).ops.is_empty());
    }

    // The H-3c round F3: a verb-rich type must not ask the compositor for a
    // surface taller than the display (refused = no menu at all); the list
    // scrolls inside the cap instead, the selection always in the window.
    #[test]
    fn a_tall_list_caps_at_the_display_and_scrolls_to_the_selection() {
        let text: String = (0..40)
            .map(|i| alloc::format!("path v{} echo {} {{}}\n", i, i))
            .collect();
        let rules = parse(&text, false);
        let mut m = build_menu(&rules, "path", "/x");
        assert_eq!(m.items.len(), 40);
        let mut gs = GlyphSource::new_vendored(64);
        let (_, uncapped) = menu_size(&m, &sheet(), &mut gs, u32::MAX);
        let (w, h) = menu_size(&m, &sheet(), &mut gs, 200);
        assert!(
            uncapped > 200 && h == 200,
            "uncapped {} capped {}",
            uncapped,
            h
        );
        let (first, fit) = item_window(&m, h, &sheet(), &gs);
        assert_eq!(first, 0);
        assert!(fit >= 2 && fit < 40, "fit {}", fit);
        for _ in 0..39 {
            m.key(MenuKey::Down);
        }
        assert_eq!(m.sel, 39);
        let (first, _) = item_window(&m, h, &sheet(), &gs);
        assert_eq!(first, 40 - fit, "the window ends at the selection");
        // The selected band lies inside the surface.
        let c = menu_list(&m, w, h, &sheet(), &mut gs);
        let band = c
            .ops
            .iter()
            .find_map(|o| match o {
                Op::Rect {
                    y,
                    h: bh,
                    color: 0xFFCEC4B6,
                    ..
                } => Some((*y, *bh as i32)),
                _ => None,
            })
            .expect("the selected item's band");
        assert!(
            band.0 >= 0 && band.0 + band.1 <= h as i32,
            "band {:?} in h {}",
            band,
            h
        );
        // Glyph rows drawn = the window, not the whole list.
        let glyph_ops = c
            .ops
            .iter()
            .filter(|o| matches!(o, Op::Glyphs { .. }))
            .count();
        assert!(
            glyph_ops <= fit + 2,
            "{} glyph ops for a {}-row window",
            glyph_ops,
            fit
        );
        // The wheel: up moves toward the top, clamped; down clamps at the end.
        m.wheel(3);
        assert_eq!(m.sel, 36);
        m.wheel(-100);
        assert_eq!(m.sel, 39);
        m.wheel(1000);
        assert_eq!(m.sel, 0);
        let mut empty = build_menu(&rules, "pid", "1");
        empty.wheel(-1);
        assert_eq!(empty.sel, 0);
    }
    /// HALCYON-INSTRUMENT 14.9: the tile verb menu's four shell-owned items,
    /// enabled by the tile's state (Restart for a retained tile, Close for
    /// one that is not the last), the two unbuilt ones disabled behind a separator; the
    /// keyboard skips disabled items and never activates one.
    #[test]
    fn the_tile_menu_offers_restart_and_close_by_state_and_skips_the_disabled() {
        let m = tile_menu(7, "ut", false, false);
        assert_eq!((m.ty.as_str(), m.refv.as_str()), ("tile", "ut"));
        let labels: Vec<&str> = m.items.iter().map(|i| i.label.as_str()).collect();
        assert_eq!(labels, ["Restart", "Close", "Rename tile\u{2026}", "Move to workspace\u{2026}"]);
        assert!(!m.items[0].enabled, "a live tile does not restart");
        assert!(!m.items[1].enabled, "the last tile is protected");
        assert!(!m.items[2].enabled && !m.items[3].enabled);
        assert!(m.items[2].separator_before && !m.items[1].separator_before);
        let mut m2 = tile_menu(7, "ut", true, true);
        assert!(m2.items[0].enabled && m2.items[1].enabled);
        assert_eq!(m2.sel, 0);
        assert_eq!(m2.key(MenuKey::Down), None);
        assert_eq!(m2.sel, 1);
        assert_eq!(m2.key(MenuKey::Down), None);
        assert_eq!(m2.sel, 1, "the disabled tail is skipped");
        assert_eq!(m2.key(MenuKey::End), None);
        assert_eq!(m2.sel, 1);
        assert_eq!(m2.key(MenuKey::Home), None);
        assert_eq!(m2.sel, 0);
        assert_eq!(m2.key(MenuKey::Enter), Some(Action::Internal(String::from("tile restart 7"))));
        m2.sel = 1;
        assert_eq!(m2.key(MenuKey::Enter), Some(Action::Internal(String::from("tile close 7"))));
        m2.sel = 2;
        assert_eq!(m2.key(MenuKey::Enter), None, "a disabled item never activates");
        assert_eq!(m2.key(MenuKey::Up), None);
        assert_eq!(m2.sel, 1);
        // Every item disabled: Enter yields nothing, the selection stays.
        let mut m3 = tile_menu(1, "x", false, false);
        assert_eq!(m3.sel, 0);
        assert_eq!(m3.key(MenuKey::Enter), None);
        assert_eq!(m3.key(MenuKey::Down), None);
        assert_eq!(m3.sel, 0);
        assert_eq!(menu_key(102, 0, false), MenuKey::Home);
        assert_eq!(menu_key(107, 0, false), MenuKey::End);
    }

    /// 14.2 on Carbon: the Instrument menu's geometry and inks -- `pane`
    /// ground, the `structure` border, the 24 title row, 28 rows, the
    /// selected row on `hover` with the 2 x 16 `amber` mark at y 6, a
    /// separator inset 8 with a 4 margin, disabled labels in `dim`; a
    /// disabled selection paints no band; the legacy list is unchanged.
    #[test]
    fn the_instrument_menu_is_the_round_two_look() {
        let s = crate::layout::sheet_for(
            &libhalcyon::instrument::Bundle::builtin(libhalcyon::instrument::Profile::Instrument),
            100,
            crate::layout::TEST_DISPLAY_W,
        );
        let mut gs = GlyphSource::new_vendored(64);
        let m = tile_menu(7, "renderer.rs", true, true);
        let (w, h) = menu_size(&m, &s, &mut gs, 900);
        assert!((224..=320).contains(&w), "clamped to 14.2's width: {}", w);
        // 4 + 24 + 1 + 4 x 28 + (4 + 1 + 4) + 4
        assert_eq!(h, 154);
        let c = menu_list(&m, w, h, &s, &mut gs);
        assert!(matches!(c.ops[0], Op::Clear { color: 0xFF0B_0D0E }), "pane ground");
        let rects: Vec<(i32, i32, u32, u32, u32)> = c
            .ops
            .iter()
            .filter_map(|op| match *op {
                Op::Rect { x, y, w, h, color } => Some((x, y, w, h, color)),
                _ => None,
            })
            .collect();
        assert!(rects.contains(&(0, 0, w, 1, 0xFF45_4B48)), "the structure border: {:?}", rects);
        assert!(rects.contains(&(4, 29, w - 8, 28, 0xFF19_1C1D)), "the selected row's band: {:?}", rects);
        assert!(rects.contains(&(4, 35, 2, 16, 0xFFC7_B98B)), "the amber mark: {:?}", rects);
        assert!(rects.contains(&(12, 89, w - 24, 1, 0xFF29_2D2B)), "the separator: {:?}", rects);
        let inks: Vec<u32> = c
            .ops
            .iter()
            .filter_map(|op| match *op {
                Op::Glyphs { color, .. } => Some(color),
                _ => None,
            })
            .collect();
        assert_eq!(inks.iter().filter(|&&k| k == 0xFF73_7A76).count(), 2, "two disabled labels: {:?}", inks);
        assert!(inks.iter().filter(|&&k| k == 0xFFF2_F3EF).count() >= 3, "the label + two enabled items: {:?}", inks);
        let mut m2 = m.clone();
        m2.sel = 2;
        let c2 = menu_list(&m2, w, h, &s, &mut gs);
        assert!(!c2.ops.iter().any(|op| matches!(op, Op::Rect { color: 0xFF19_1C1D, .. })));
        let ls = sheet();
        let lc = menu_list(&m, 200, 100, &ls, &mut gs);
        assert!(matches!(lc.ops[0], Op::Clear { color } if color == ls.theme.raised), "the legacy ground");
        let (lw, lh) = menu_size(&m, &ls, &mut gs, 900);
        assert!(lw < 224 || lh < 154, "the legacy size is the legacy size");
    }

    fn instrument() -> Sheet {
        instrument_at(100)
    }

    fn instrument_at(scale: u16) -> Sheet {
        crate::layout::sheet_for(
            &libhalcyon::instrument::Bundle::builtin(libhalcyon::instrument::Profile::Instrument),
            scale,
            crate::layout::TEST_DISPLAY_W,
        )
    }

    /// The rows of the surface where the pointer finds item `i`.
    fn found(m: &Menu, i: usize, w: u32, h: u32, s: &Sheet, gs: &GlyphSource) -> Vec<i32> {
        (-5..h as i32 + 5).filter(|&y| item_at(m, w as i32 / 2, y, w, h, s, gs) == Some(i)).collect()
    }

    #[test]
    fn the_pointer_finds_an_item_where_it_is_painted() {
        for (s, band, side) in [(sheet(), 0xFFCE_C4B6u32, 1), (instrument(), 0xFF19_1C1D, 4)] {
            let mut gs = GlyphSource::new_vendored(64);
            // Two rows apart by a separator, and a list with more than fits.
            let mut apart = tile_menu(7, "ut", true, true);
            apart.items[2].enabled = true;
            apart.items[3].enabled = true;
            let many = workspace_menu(&[1, 2, 3, 4, 5, 6, 7, 8, 9], 0);
            for (mut m, cap) in [(apart, 900), (many, 150)] {
                let (w, h) = menu_size(&m, &s, &mut gs, cap);
                let mut seen = 0;
                for i in 0..m.items.len() {
                    m.sel = i;
                    m.top = item_window(&m, h, &s, &gs).0;
                    let c = menu_list(&m, w, h, &s, &mut gs);
                    let painted: Vec<(i32, i32)> = c
                        .ops
                        .iter()
                        .filter_map(|o| match *o {
                            Op::Rect { y, h, color, .. } if color == band => Some((y, y + h as i32)),
                            _ => None,
                        })
                        .collect();
                    assert_eq!(painted.len(), 1, "premise: one band");
                    let want: Vec<i32> = (painted[0].0..painted[0].1).collect();
                    assert_eq!(found(&m, i, w, h, &s, &gs), want, "item {i} of {}", m.ty);
                    seen += 1;
                    let y = want[0] + 1;
                    for (x, hit) in [(side - 1, None), (side, Some(i)), (w as i32 - side - 1, Some(i)), (w as i32 - side, None)] {
                        assert_eq!(item_at(&m, x, y, w, h, &s, &gs), hit, "x {x}");
                    }
                }
                assert_eq!(seen, m.items.len());
            }
        }
    }

    /// A menu as a paint leaves it, with a pointer that is free in it.
    fn painted(mut m: Menu, cap: u32, s: &Sheet, gs: &mut GlyphSource) -> (Menu, u32, u32) {
        let (w, h) = menu_size(&m, s, gs, cap);
        m.top = item_window(&m, h, s, gs).0;
        m.pointer = Pointer::Free;
        (m, w, h)
    }

    #[test]
    fn the_pointer_selects_and_its_press_chooses() {
        for s in [sheet(), instrument()] {
            let mut gs = GlyphSource::new_vendored(64);
            let (mut m, w, h) = painted(tile_menu(7, "ut", true, true), 900, &s, &mut gs);
            let at: Vec<(i32, i32)> = (0..4).map(|i| (w as i32 / 2, found(&m, i, w, h, &s, &gs)[0])).collect();
            let title = (w as i32 / 2, s.ipx(MENU_PAD_Y));
            assert_eq!((m.point(at[1], w, h, &s, &gs), m.sel), (true, 1));
            assert!(!m.point(at[1], w, h, &s, &gs), "no news, no repaint");
            assert!(!m.point(title, w, h, &s, &gs) && m.sel == 1, "beside the rows nothing changes");
            assert!(!m.point(at[2], w, h, &s, &gs) && m.sel == 1, "a disabled item is not selected");
            for beside in [at[2], title, (w as i32 / 2, h as i32 - 1)] {
                assert_eq!((m.press(beside, w, h, &s, &gs), m.sel), (None, 1), "{beside:?}");
            }
            // The item under the pointer, whichever the keyboard had selected.
            assert_eq!(m.press(at[0], w, h, &s, &gs), Some(Action::Internal(String::from("tile restart 7"))));
        }
    }

    #[test]
    fn a_list_stands_still_under_the_pointer() {
        let (s, mut gs) = (instrument(), GlyphSource::new_vendored(64));
        let (mut m, w, h) = painted(workspace_menu(&[1, 2, 3, 4, 5, 6, 7, 8, 9], 8), 150, &s, &mut gs);
        let (top, fit) = item_window(&m, h, &s, &gs);
        assert!(top > 0 && fit > 1, "premise: the list is scrolled to its end");
        let y = found(&m, top, w, h, &s, &gs)[0];
        assert!(m.point((50, y), w, h, &s, &gs));
        assert_eq!((m.sel, item_window(&m, h, &s, &gs).0), (top, top));
        assert_eq!(item_at(&m, 50, y, w, h, &s, &gs), Some(top), "the same item is there");
        // The wheel and a press before the next paint: what was seen is chosen.
        m.wheel(3);
        assert!(item_window(&m, h, &s, &gs).0 < top, "premise: the next paint scrolls it");
        assert_eq!(m.press((50, y), w, h, &s, &gs), Some(m.items[top].action.clone()));
        m.key(MenuKey::Up);
        assert_eq!(item_window(&m, h, &s, &gs).0, top - 1, "the keyboard scrolls it by one");
    }

    /// A menu with rules between its rows, at every height: the selection is on a whole row, and
    /// where a row is left out there was no room for it.
    #[test]
    fn a_list_with_rules_shows_whole_rows_at_every_height() {
        for s in [sheet(), instrument(), instrument_at(150)] {
            let mut gs = GlyphSource::new_vendored(64);
            let mut m = workspace_menu(&[1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12], 0);
            for i in [1, 2, 7] {
                m.items[i].separator_before = true;
            }
            let (_, all) = menu_size(&m, &s, &mut gs, u32::MAX);
            let (rh, pad) = (row_h(&gs, &s), if s.profile == instrument().profile { INST_PAD } else { MENU_PAD_Y });
            let above = |it: &MenuItem| rh + if it.separator_before { sep_h(&s) } else { 0 };
            let least = (2 * s.ipx(pad) + title_h(&gs, &s) + s.hairline + rh) as u32;
            for h in least..=all {
                let room = h as i32 - s.ipx(pad);
                for sel in (0..12).chain((0..12).rev()) {
                    m.sel = sel;
                    m.top = item_window(&m, h, &s, &gs).0;
                    let rows = item_rows(&m, m.top, h, &s, &gs);
                    let &(last, y) = rows.last().unwrap();
                    assert!(rows.iter().any(|r| r.0 == sel), "{sel} of {h}");
                    assert!(y + rh <= room, "row {last} ends at {} of {room}", y + rh);
                    match m.items.get(last + 1) {
                        Some(next) => assert!(y + rh + above(next) > room, "{h}: room for {}", last + 1),
                        None if m.top > 0 => {
                            // The row above the first one brings the rule of the first one along.
                            let more = above(&m.items[m.top]);
                            assert!(y + rh + more > room, "{h}: room for {}", m.top - 1);
                        }
                        None => {}
                    }
                }
                // Shown last on a lower display: the rows above come back.
                (m.sel, m.top) = (11, 0);
                let first = item_window(&m, h, &s, &gs);
                m.top = 11;
                assert_eq!(item_window(&m, h, &s, &gs), first, "{h}: from the last row alone");
            }
            m.sel = 11;
            m.top = 0;
            assert_eq!(item_window(&m, all, &s, &gs), (0, 12), "its own size shows all of it");
        }
    }

    /// (x, ink, width) of the runs of a menu's rows, in their order.
    fn row_runs(c: &Cartoon) -> Vec<(i32, u32, i32)> {
        let runs = c.ops.iter().filter_map(|op| match *op {
            Op::Glyphs { baseline_x, color, start, count, .. } => {
                let g = &c.runs[start as usize..(start + count) as usize];
                Some((baseline_x, color, g.iter().map(|r| r.advance).sum()))
            }
            _ => None,
        });
        runs.skip(1).collect()
    }

    #[test]
    fn what_is_in_force_has_a_check_that_no_label_reaches() {
        let s = instrument();
        let mut gs = GlyphSource::new_vendored(64);
        let mut m = workspace_menu(&[1, 2, 3], 0);
        let (w0, h0) = menu_size(&m, &s, &mut gs, 900);
        assert_eq!(row_runs(&menu_list(&m, w0, h0, &s, &mut gs)).len(), 3, "no check, no run for one");
        m.items[1].checked = true;
        for (label, whole) in [("A keyboard's title that is just wide", true), (&"long ".repeat(20), false)] {
            m.items[2].label = String::from(label);
            let (w, h) = menu_size(&m, &s, &mut gs, 900);
            assert_eq!(h, h0);
            let runs = row_runs(&menu_list(&m, w, h, &s, &mut gs));
            assert_eq!(runs.len(), 4);
            let col = w as i32 - 4 - 10 - 16;
            assert_eq!((runs[2].0, runs[2].1), (col, s.inst.amber), "after the label of its own row");
            let label_w = run_width(&mut gs, s.face_body, s.px(INST_ITEM_PX), label.chars());
            assert_eq!(runs[3].2 >= label_w - 1, whole, "{} of {label_w}", runs[3].2);
            assert!(runs[3].0 + runs[3].2 <= col - 9, "{label}: {} at {col}", runs[3].0 + runs[3].2);
        }
        // A label that is too long for a menu without checks ends in it too.
        m.items[1].checked = false;
        let (w, h) = menu_size(&m, &s, &mut gs, 900);
        let long = row_runs(&menu_list(&m, w, h, &s, &mut gs))[2];
        assert!(w == 320 && long.0 + long.2 <= 320 - 14, "{long:?}");
    }

    /// Every place on two small displays where an object can be clicked twice.
    #[test]
    fn a_double_click_on_an_object_chooses_nothing() {
        for (scale, display) in [(100, (1280, 800)), (150, (1280, 720)), (200, (1280, 800))] {
            for s in [crate::layout::daylight_sheet(scale), instrument_at(scale)] {
                let mut gs = GlyphSource::new_vendored(64);
                let (m, w, h) = painted(build_menu(&parse(include_str!("../../lib/beacon/verbs.default"), false), "path", "/lib/x"), display.1, &s, &mut gs);
                let first = found(&m, 0, w, h, &s, &gs)[0];
                let tall = s.ipx(16) as u32;
                let mut over_an_item = 0;
                let far = s.ipx(HOLD_SLOP);
                for y in (0..display.1 - tall).step_by(7) {
                    for x in [0, 300, display.0 - w / 2, display.0 - 1] {
                        let mut m = m.clone();
                        m.pointer = Pointer::Opener;
                        let at = (x, y + tall / 2);
                        let to = m.place(at, y, (w, h), display, &s);
                        // The compositor's part: the rect, and the pointer in it.
                        let corner = (to.0.min(display.0 - w), to.1.min(display.1 - h));
                        let route = |p: (i32, i32)| {
                            ((p.0 - corner.0 as i32).clamp(0, w as i32 - 1), (p.1 - corner.1 as i32).clamp(0, h as i32 - 1))
                        };
                        let pointer = (at.0 as i32, at.1 as i32);
                        assert_eq!(m.pointer, Pointer::Held(route(pointer).0, route(pointer).1));
                        for (dx, dy) in [(0, 0), (4, 0), (far, 0), (0, 3), (0, -3), (-far, far), (far, -far)] {
                            let mut m = m.clone();
                            let drift = route((pointer.0 + dx, pointer.1 + dy));
                            over_an_item += item_at(&m, drift.0, drift.1, w, h, &s, &gs).is_some() as i32;
                            assert!(!m.point(drift, w, h, &s, &gs), "{scale} %, {at:?}, drift {dx},{dy}");
                            assert_eq!((m.press(drift, w, h, &s, &gs), m.sel), (None, 0), "{scale} %, {at:?}, drift {dx},{dy}");
                        }
                        // The hand goes to the first item and chooses it, unless it is there.
                        let go = (w as i32 / 2, first + 1);
                        let (hx, hy) = route(pointer);
                        if (go.0 - hx).abs().max((go.1 - hy).abs()) > s.ipx(HOLD_SLOP) {
                            m.point(go, w, h, &s, &gs);
                            assert_eq!(m.press(go, w, h, &s, &gs), Some(m.items[0].action.clone()));
                        }
                    }
                }
                let fits_somewhere = s.profile != libhalcyon::instrument::Profile::Instrument || scale == 100;
                assert_eq!(over_an_item == 0, fits_somewhere, "premise at {scale} %: {over_an_item}");
            }
        }
    }

    /// A menu that the keyboard opened does not know where the pointer rests.
    #[test]
    fn a_tremor_does_not_take_the_choice_from_the_keyboard() {
        let (s, mut gs) = (instrument(), GlyphSource::new_vendored(64));
        let (mut m, w, h) = painted(tile_menu(7, "ut", true, true), 900, &s, &mut gs);
        m.pointer = tile_menu(7, "ut", true, true).pointer;
        assert_eq!(m.place((40, 50), 40, (w, h), (1280, 800), &s), (40, 50));
        let y = found(&m, 1, w, h, &s, &gs)[4];
        assert_eq!(m.press((60, y), w, h, &s, &gs), None, "a press where nobody has seen the pointer");
        for (dx, dy) in [(0, 0), (1, 0), (0, 1), (8, -3), (-8, 8), (0, 0)] {
            assert!(!m.point((60 + dx, y + dy), w, h, &s, &gs) && m.sel == 0, "{dx},{dy}");
            assert_eq!(m.press((60 + dx, y + dy), w, h, &s, &gs), None);
        }
        assert!(m.point((69, y), w, h, &s, &gs), "nine away: the hand is moving it");
        assert!(!m.point((60, y), w, h, &s, &gs) && m.sel == 1, "and it stays free");
        assert_eq!(m.press((60, y), w, h, &s, &gs), Some(Action::Internal(String::from("tile close 7"))));
    }

    #[test]
    fn a_menu_that_does_not_fit_below_goes_above_its_object() {
        let s = sheet();
        assert_eq!(place_y(700, 100, 690, 800, &s), 700, "just fits");
        assert_eq!(place_y(701, 100, 690, 800, &s), 690 - 4 - 100);
        assert_eq!(place_y(701, 100, 104, 800, &s), 0);
        assert_eq!(place_y(701, 100, 103, 800, &s), 701, "no room above either: the compositor's");
        assert_eq!(place_y(5, 100, 0, u32::MAX, &s), 5, "a display of unknown size");
    }
}

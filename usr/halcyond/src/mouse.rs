// halcyond::mouse -- the left button over a transcript
// (docs/HALCYON-INTERACTION-TRANSCRIPT.md section 8).
//
// A press alone does nothing. Moved on from, it selects what it goes over;
// repeated in its place, a word and then a line; let go of where it was, it is
// a click. What the button went down on is settled at the press: while the keys
// are the program's, output goes on, and what the reader pressed on may have
// moved by the time the press turns out to be a drag. So the press freezes the
// view, unseen, and a drag begins in that.

use alloc::vec::Vec;

use crate::inlinecache::InlineCache;
use crate::inspect::Unit;
use crate::layout::Sheet;
use crate::menu::Placed;
use crate::raster::GlyphSource;
use textnav::Pos;

/// Presses no further apart than this follow each other.
const AGAIN_NS: u64 = 500_000_000;
/// How far the pointer may stray, in logical pixels, in a press that is no
/// drag and between two presses that follow each other.
const SLOP: i32 = 4;
/// How long a drag held at the view's edge rests on a line,
const REST_NS: u64 = 40_000_000;
/// and after how many rests it goes a line further each time.
const RESTS: u32 = 25;

/// Where a host's last frame has each block: its key, its top, its height.
pub type Frame = Vec<(u64, i32, i32)>;

/// What a host shows.
pub struct Shown<'a> {
    pub frame: &'a mut Frame,
    /// The height of its surface.
    pub h: i32,
    pub sheet: &'a Sheet,
    /// Its pictures, which a frozen view shows but does not keep.
    pub media: &'a mut InlineCache,
}

/// A host's frozen view, as `Inspection` has it, laid as the host lays it.
pub trait Reads {
    fn pos_at(&mut self, s: &mut Shown<'_>, at: (i32, i32), gs: &mut GlyphSource) -> Option<Pos>;
    fn go_on(&mut self, s: &mut Shown<'_>, n: i32, x: i32, gs: &mut GlyphSource) -> Pos;
    fn select(&mut self, from: Pos, to: Pos, unit: Unit);
    fn click(&mut self, at: Pos);
}

/// What letting go of the button ended.
#[derive(Clone, PartialEq, Eq, Debug)]
pub enum Release {
    /// Nothing: the press was not here, or was let go of before.
    Nothing,
    /// A selection.
    Selected,
    /// A click, on this object if on any.
    Click(Option<Placed>),
    /// What would have been a selection: at the press there was no memory for a
    /// frozen view.
    NoMemory,
}

/// A press on text.
struct Hold<V> {
    from: Pos,
    to: Pos,
    unit: Unit,
    /// It has selected something.
    drags: bool,
    /// What was shown at the press, while nothing is inspected.
    view: Option<(V, Frame)>,
    /// When a drag at the view's edge goes on, and how often it has.
    due: Option<u64>,
    rests: u32,
}

/// The pointer over one transcript, and what its left button is doing.
pub struct Mouse<V> {
    /// Where it is, once anything has said so.
    at: Option<(i32, i32)>,
    /// It has moved since the drag was last taken to it.
    moved: bool,
    /// The last press, when it was, and how many it makes that follow each
    /// other.
    last: Option<((i32, i32), u64, u8)>,
    /// The button is down: where it went down, on which object, on which text.
    down: Option<((i32, i32), Option<Placed>, Option<Hold<V>>)>,
    /// It went down on text that there was no memory to freeze.
    short: bool,
}

impl<V> Default for Mouse<V> {
    fn default() -> Mouse<V> {
        Mouse { at: None, moved: false, last: None, down: None, short: false }
    }
}

fn near(a: (i32, i32), b: (i32, i32), sheet: &Sheet) -> bool {
    let slop = sheet.ipx(SLOP);
    (a.0 - b.0).abs() <= slop && (a.1 - b.1).abs() <= slop
}

impl<V: Reads> Mouse<V> {
    /// The pointer moved. A drag goes there with the next `drag`.
    pub fn moved(&mut self, at: (i32, i32)) {
        self.at = Some(at);
        self.moved = true;
    }

    pub fn at(&self) -> Option<(i32, i32)> {
        self.at
    }

    /// Forget the press: what it was on is no longer what is shown.
    pub fn let_go(&mut self) {
        self.down = None;
    }

    /// The view that a press froze, which nobody has seen: a drag begins in it.
    pub fn unseen(&self) -> Option<&V> {
        self.down.as_ref()?.2.as_ref()?.view.as_ref().map(|v| &v.0)
    }

    pub fn unseen_mut(&mut self) -> Option<&mut V> {
        self.down.as_mut()?.2.as_mut()?.view.as_mut().map(|v| &mut v.0)
    }

    /// The last click opened a menu: the next press meets that, not the same place again.
    pub fn opened_a_menu(&mut self) {
        self.last = None;
    }

    /// The left button went down on `object`, if on any. `freeze` makes a
    /// frozen view of what is shown, None without the memory for one.
    pub fn press(
        &mut self,
        now: u64,
        object: Option<Placed>,
        insp: &mut Option<V>,
        freeze: impl FnOnce() -> Option<V>,
        s: &mut Shown<'_>,
        gs: &mut GlyphSource,
    ) {
        let Some(at) = self.at else {
            return;
        };
        let nth = match self.last {
            Some((p, then, n)) if near(p, at, s.sheet) && now.saturating_sub(then) <= AGAIN_NS => n % 3 + 1,
            _ => 1,
        };
        self.last = Some((at, now, nth));
        self.moved = false;
        // An app's screen has no blocks, and no text to select.
        let wants = insp.is_none() && !s.frame.is_empty();
        let mut view = if wants { freeze().map(|v| (v, s.frame.clone())) } else { None };
        self.short = wants && view.is_none();
        let from = insp.as_mut().or(view.as_mut().map(|v| &mut v.0)).and_then(|i| i.pos_at(s, at, gs));
        let hold = from.map(|from| Hold {
            from,
            to: from,
            unit: [Unit::Char, Unit::Word, Unit::Line][usize::from(nth - 1)],
            drags: false,
            view,
            due: None,
            rests: 0,
        });
        self.down = Some((at, object, hold));
        self.drag(now, insp, s, gs);
    }

    /// Take a drag to where the pointer is, and on past the view's edge when
    /// that is due. Whether what is shown changed.
    pub fn drag(
        &mut self,
        now: u64,
        insp: &mut Option<V>,
        s: &mut Shown<'_>,
        gs: &mut GlyphSource,
    ) -> bool {
        let (Some(at), Some((from_at, _, Some(d)))) = (self.at, self.down.as_mut()) else {
            return false;
        };
        let due = |d: &Hold<V>| d.due.is_some_and(|t| t <= now);
        let begins = !d.drags && (d.unit != Unit::Char || !near(*from_at, at, s.sheet));
        if !(begins || due(d) || d.drags && self.moved) {
            return false;
        }
        if let Some((view, frame)) = d.view.take() {
            *insp = Some(view);
            *s.frame = frame;
        }
        let Some(i) = insp.as_mut() else {
            self.down = None;
            return false;
        };
        d.drags = true;
        // A pointer past an edge is said to be on it.
        let way = match at.1 {
            y if y <= 0 => -1,
            y if y >= s.h - 1 => 1,
            _ => 0,
        };
        if core::mem::take(&mut self.moved) {
            d.to = i.pos_at(s, at, gs).unwrap_or(d.to);
            match way {
                0 => (d.due, d.rests) = (None, 0),
                _ => d.due = d.due.or(Some(now + REST_NS)),
            }
        }
        if due(d) {
            let on = i.go_on(s, way * (1 + (d.rests / RESTS) as i32), at.0, gs);
            d.due = (on != d.to).then_some(now + REST_NS);
            d.rests += 1;
            d.to = on;
        }
        i.select(d.from, d.to, d.unit);
        true
    }

    /// When a drag at the view's edge is due to go on.
    pub fn due(&self) -> Option<u64> {
        self.down.as_ref()?.2.as_ref()?.due
    }

    /// The left button came up. A click in an inspected view places the caret.
    pub fn release(
        &mut self,
        now: u64,
        insp: &mut Option<V>,
        s: &mut Shown<'_>,
        gs: &mut GlyphSource,
    ) -> Release {
        self.drag(now, insp, s, gs);
        let Some((from, object, hold)) = self.down.take() else {
            return Release::Nothing;
        };
        let once = self.last.is_none_or(|l| l.2 == 1) && self.at.is_none_or(|at| near(from, at, s.sheet));
        if self.short && !once {
            return Release::NoMemory;
        }
        if hold.as_ref().is_some_and(|d| d.drags) {
            return Release::Selected;
        }
        if let (Some(i), Some(d)) = (insp.as_mut(), hold) {
            i.click(d.from);
        }
        Release::Click(object)
    }
}

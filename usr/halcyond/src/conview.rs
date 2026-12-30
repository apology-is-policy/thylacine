// halcyond::conview -- a reader in the console renderer's transcript
// (docs/HALCYON-INTERACTION-TRANSCRIPT.md): a still copy of that, and where in
// it they are. A session's tile has its own (`tile::Reader`), which lays the
// blocks as one flow; this is for the renderer that lays each by itself.

use core::cell::Cell;

use crate::input::Act;
use crate::inspect::{Inspection, Part, Rows, Unit, Want, OPEN_KEY, TAIL_KEY};
use crate::layout::{lay, pending_block, Edge, LaidBlock, Lead, Sheet, View};
use crate::menu::{object_under, Placed};
use crate::mouse::{Mouse, Reads, Shown};
use crate::raster::GlyphSource;
use crate::transcript::{Block, Transcript};
use textnav::Pos;

pub struct Reader {
    pub i: Inspection,
    still: Transcript,
    /// The width the last frame laid text at.
    width: Cell<i32>,
    /// What all this takes.
    holds: usize,
}

/// What the history has dropped goes from the view that is read, or else from one that a
/// press has frozen and nobody has seen. Only the first costs history. In every pass.
pub fn keep_up(reader: Option<&mut Reader>, mouse: &mut Mouse<Reader>, live: &mut Transcript) {
    match (reader, mouse.unseen_mut()) {
        (Some(r), _) => r.keep_up(live),
        (None, Some(r)) => r.follow(live),
        (None, None) => live.nobody_reads(),
    }
}

/// Of a block by itself, what is asked for.
fn part(b: &Block, width: i32, sheet: &Sheet, gs: &mut GlyphSource, view: View, row: Option<(usize, usize)>) -> LaidBlock {
    lay(b, width, sheet, gs, None, &Edge::default(), &Lead::default(), b.failed(), view, row).0
}

impl Reader {
    /// Everything printed so far, with the caret where the shell's is. None when there is
    /// no memory for that but what a frame needs (`ballast`), as for a tile's.
    pub fn new(t: &Transcript, query: &str, width: i32) -> Option<Reader> {
        let tail = pending_block(t.pending_line(), &t.open_block().styles);
        let takes = core::mem::size_of::<Reader>() + Inspection::cost_of(t, 1) + tail.footprint();
        let (rows, _room) = Rows::for_reader(t, 1, 2 * takes + t.marks_bytes())?;
        let still = t.still();
        let mut i = Inspection::with(rows, &still, tail, (0, 0, t.pending_col()));
        i.query = query.into();
        let holds = i.cost(&still);
        Some(Reader { i, still, width: Cell::new(width), holds })
    }

    /// A frame lays text at this width from here on.
    pub fn laid_at(&self, width: i32) {
        self.width.set(width);
    }

    /// What is shown while they read.
    pub fn shown(&self) -> &Transcript {
        &self.still
    }

    /// What the history has dropped goes from the view too.
    pub fn follow(&mut self, live: &Transcript) {
        self.still.drop_to(live.blocks_dropped());
    }

    /// The same of one that is shown, whose bytes count against the history's budget.
    pub fn keep_up(&mut self, live: &mut Transcript) {
        self.follow(live);
        live.set_held_beside(self.holds);
        self.follow(live);
    }

    /// Both take another theme's colours.
    pub fn remap_palette(&mut self, live: &mut Transcript, old: vt::Palette, new: vt::Palette) {
        self.keep_up(live);
        live.remap_palette_with(&mut self.still, old, new);
        self.i.remap_palette(old, new);
    }

    /// The view is about to be shown `up` from its bottom.
    pub fn show(&mut self, up: &mut i32) {
        self.i.show(&self.still, up);
    }

    /// Go on with a search for a slice; whether it ended.
    pub fn search(&mut self) -> bool {
        self.i.search(&self.still)
    }

    /// One KEY event (`Inspection::key`).
    pub fn key(&mut self, key: (u16, u32, u16, u32), half: i32, sheet: &Sheet, gs: &mut GlyphSource) -> Act {
        let width = self.width.get();
        self.i.key(&self.still, key, half, sheet, gs, |w: Want<'_>, gs| part(w.block, width, sheet, gs, w.view, w.row))
    }

    pub fn yank(&self) -> alloc::string::String {
        self.i.yank(&self.still)
    }

    /// The part the caret's line is in, and the line's top and height there.
    pub fn caret_line(&self, sheet: &Sheet, gs: &mut GlyphSource) -> Option<(Part, i32, i32)> {
        let of = self.i.caret_part(&self.still)?;
        let (y, h) =
            self.i.caret_line(&self.still, sheet, gs, |w, gs| part(w.block, self.width.get(), sheet, gs, w.view, w.row))?;
        Some((of, y, h))
    }

    /// The object at the caret, or the first on its row, where `frame` has it.
    pub fn object_at_caret(&self, frame: &[(u64, i32, i32)], sheet: &Sheet, gs: &mut GlyphSource) -> Option<Placed> {
        let (of, ((x, y, w, h), ty, refv)) =
            self.i.object_box(&self.still, sheet, gs, |w, gs| part(w.block, self.width.get(), sheet, gs, w.view, w.row))?;
        let key = self.i.key_of(&self.still, of)?;
        let by = frame.iter().find(|f| f.0 == key)?.1;
        Some(((x.min(self.width.get()), by + y, w, h), ty, refv))
    }
}

impl Reads for Reader {
    fn pos_at(&mut self, s: &mut Shown<'_>, at: (i32, i32), gs: &mut GlyphSource) -> Option<Pos> {
        let (width, sheet) = (self.width.get(), s.sheet);
        self.i.pos_at(&self.still, s.frame, at, sheet, gs, |w, gs| part(w.block, width, sheet, gs, w.view, w.row))
    }

    fn go_on(&mut self, s: &mut Shown<'_>, n: i32, x: i32, gs: &mut GlyphSource) -> Pos {
        let (width, sheet) = (self.width.get(), s.sheet);
        self.i.go_on(&self.still, n, x, sheet, gs, |w, gs| part(w.block, width, sheet, gs, w.view, w.row))
    }

    fn select(&mut self, from: Pos, to: Pos, unit: Unit) {
        self.i.select(&self.still, from, to, unit);
    }

    fn click(&mut self, at: Pos) {
        self.i.click(&self.still, at);
    }
}

/// The object at a point of the surface, where `frame` has what was shown: `t`,
/// or what a reader there reads.
pub fn object_at(
    t: &Transcript,
    reader: Option<&Reader>,
    frame: &[(u64, i32, i32)],
    (x, y): (i32, i32),
    width: i32,
    sheet: &Sheet,
    gs: &mut GlyphSource,
) -> Option<Placed> {
    let t = reader.map_or(t, |r| &r.still);
    let &(key, by, _) = frame.iter().find(|f| y >= f.1 && y < f.1 + f.2)?;
    let b = match key {
        OPEN_KEY => t.open_block(),
        // The shell's line has no object.
        TAIL_KEY => return None,
        id => t.frozen_blocks().iter().find(|b| b.id == id)?,
    };
    let ((ox, oy, w, h), ty, refv) = object_under(b, (x, y - by), |view, row| part(b, width, sheet, gs, view, row))?;
    Some(((ox, by + oy, w, h), ty, refv))
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::inlinecache::InlineCache;
    use crate::layout::{daylight_sheet, layout_block};
    use crate::mouse::{Frame, Mouse, Release};
    use alloc::string::String;
    use alloc::vec::Vec;
    use beacon::wire::{self, Op};

    /// A command's output: a word that is the object `/lib/{name}`, and a line.
    fn said(name: &str) -> Vec<u8> {
        let mut b = Vec::new();
        wire::open(&mut b, Op::Zone, &[("k", "output")]);
        wire::open(&mut b, Op::Obj, &[("type", "path"), ("ref", &alloc::format!("/lib/{name}"))]);
        b.extend_from_slice(name.as_bytes());
        wire::close(&mut b, Op::Obj);
        b.extend_from_slice(b" and more\na plain line\n");
        wire::close(&mut b, Op::Zone);
        b
    }

    fn told(names: &[&str], blocks: usize) -> Transcript {
        let mut t = Transcript::with_caps(libhalcyon::theme::daylight_palette(), blocks, 1 << 20, 10_000);
        for n in names {
            t.feed(&said(n));
        }
        t.feed(b"$ typed");
        t
    }

    const W: i32 = 600;

    /// Where the renderer puts each block, from the top of the view.
    fn frame(t: &Transcript, tail: i32, sheet: &Sheet, gs: &mut GlyphSource) -> Frame {
        let mut y = sheet.pad_top;
        let mut f = Frame::new();
        for (key, b) in t.frozen_blocks().iter().map(|b| (b.id, b)).chain([(OPEN_KEY, t.open_block())]) {
            let h = layout_block(b, W, sheet, gs).height;
            f.push((key, y, h));
            y += h;
        }
        f.push((TAIL_KEY, y, tail));
        f
    }

    #[test]
    fn a_reader_reads_what_there_was_while_more_is_printed() {
        let (sheet, mut gs) = (daylight_sheet(100), GlyphSource::new_vendored(64));
        let mut live = told(&["aurora", "ndb"], 64);
        let mut r = Reader::new(&live, "", W).unwrap();
        r.keep_up(&mut live);
        let all = |r: &mut Reader| {
            r.i.select(&r.still, (0, 0), (r.i.row_count() - 1, 0), Unit::Line);
            r.yank()
        };
        let was = all(&mut r);
        assert_eq!(was, "aurora and more\na plain line\nndb and more\na plain line\n$ typed");
        live.feed(b" on\n");
        live.feed(&said("late"));
        r.keep_up(&mut live);
        assert_eq!(all(&mut r), was);
        assert_eq!(all(&mut Reader::new(&live, "", W).unwrap()).matches("late").count(), 1, "the next one has it");
        // The caret begins where the shell's is, and keys move it in what is shown.
        let mut r = Reader::new(&live, "find me", W).unwrap();
        assert_eq!((r.i.caret().0, r.i.query.as_str()), (r.i.row_count() - 1, "find me"));
        for c in ['g', 'g'] {
            r.key((0, c as u32, 0, 1), 5, &sheet, &mut gs);
        }
        assert_eq!(r.i.caret(), (0, 0));
        assert_eq!(r.caret_line(&sheet, &mut gs).map(|l| l.0), Some(Part::Frozen(0)));
    }

    /// The view of a press that nobody has seen lets go of what the history drops, and
    /// costs none. Without memory for a view there is none.
    #[test]
    fn a_view_that_is_not_shown_follows_and_costs_nothing() {
        let (sheet, mut gs) = (daylight_sheet(100), GlyphSource::new_vendored(64));
        let mut live = told(&["a", "b", "c", "d"], 64);
        let mut f = frame(&live, 20, &sheet, &mut gs);
        let (mut m, mut insp, mut media) = (Mouse::default(), None, InlineCache::new(0));
        m.moved((sheet.pad_x + 5, f[0].1 + f[0].2 / 4));
        let mut s = Shown { frame: &mut f, h: 400, sheet: &sheet, media: &mut media };
        m.press(0, None, &mut insp, || Reader::new(&live, "", W), &mut s, &mut gs);
        assert!(insp.is_none() && m.unseen().is_some(), "premise");
        let had = live.frozen_blocks().len();
        live.set_max_cost(live.stored_cost());
        keep_up(None, &mut m, &mut live);
        assert_eq!(live.frozen_blocks().len(), had, "a click costs no history");
        live.set_max_cost(live.stored_cost() / 2);
        keep_up(None, &mut m, &mut live);
        assert!(live.blocks_dropped() > 0, "premise");
        assert_eq!(m.unseen().unwrap().shown().blocks_dropped(), live.blocks_dropped());
        // One that is read does cost some, until nobody reads any more.
        m.let_go();
        let mut r = Reader::new(&live, "", W).unwrap();
        live.set_max_cost(usize::MAX);
        keep_up(Some(&mut r), &mut m, &mut live);
        assert!(live.counted() > live.stored_cost());
        keep_up(None, &mut m, &mut live);
        assert_eq!(live.counted(), live.stored_cost());
        assert!(crate::short::without_spare(|| Reader::new(&live, "", W)).is_none());
        // It is copied while the room for it is held; the line that has not ended is before that.
        let line = crate::short::bare(|| pending_block(live.pending_line(), &live.open_block().styles)).1;
        let (r, bare) = crate::short::bare(|| Reader::new(&live, "abc", W));
        assert!(r.is_some() && bare == line + 1, "{bare} blocks, {line} of them the line's, and one asks");
        // It is asked for beyond a frame's part, and with too little for all of it without the list
        // that the heap has free.
        let parts = crate::aside::Parts { frame: 1 << 20, reader: 1 << 20 };
        crate::aside::ballast_is(parts);
        assert!(Reader::new(&live, "", W).is_some());
        let (all, whole) = crate::short::laid();
        assert!(all > parts.frame && whole == parts.whole(), "{all} asked for");
        let new = |room, hole| crate::short::with_room(room, hole, || Reader::new(&live, "", W)).is_some();
        assert!(!new(all - 1, false) && new(all - 1, true));
        assert!(crate::short::laid().0 < all && !new(crate::short::laid().0 - 1, true));
    }

    #[test]
    fn what_the_history_drops_goes_from_the_view_and_the_copies_are_charged() {
        let mut live = told(&["a", "b", "c", "d"], 4);
        let mut r = Reader::new(&live, "", W).unwrap();
        r.keep_up(&mut live);
        let had = r.shown().frozen_blocks().len();
        for n in ["e", "f"] {
            live.feed(&said(n));
        }
        r.keep_up(&mut live);
        let gone = live.blocks_dropped() as usize;
        assert!(gone > 0 && r.shown().blocks_dropped() == live.blocks_dropped(), "{gone}");
        assert_eq!(r.shown().frozen_blocks().len(), had - gone);
        // The copies count against the history's budget, and one that they alone fill
        // leaves the history its newest block.
        let mut live = told(&["a", "b", "c", "d"], 64);
        let mut r = Reader::new(&live, "", W).unwrap();
        let had = live.frozen_blocks().len();
        live.set_max_cost(live.stored_cost());
        assert_eq!(live.frozen_blocks().len(), had, "premise: the history alone has room");
        r.keep_up(&mut live);
        let left = live.frozen_blocks().len();
        assert!(left < had && r.shown().frozen_blocks().len() == left, "{left} of {had}");
        live.set_max_cost(r.i.cost(r.shown()));
        r.keep_up(&mut live);
        assert_eq!((live.frozen_blocks().len(), r.shown().frozen_blocks().len()), (1, 1));
    }

    #[test]
    fn keys_and_the_mouse_find_the_same_object() {
        let (sheet, mut gs) = (daylight_sheet(100), GlyphSource::new_vendored(64));
        let live = told(&["aurora", "ndb"], 64);
        let mut f = frame(&live, 20, &sheet, &mut gs);
        let mut r = Reader::new(&live, "", W).unwrap();
        let keys = |r: &mut Reader, s: &str, gs: &mut GlyphSource| {
            for c in s.chars() {
                r.key((0, c as u32, crate::input::held(c), 1), 5, &sheet, gs);
            }
        };
        keys(&mut r, "gg", &mut gs);
        let mut seen: Vec<String> = Vec::new();
        for go in ["", "]o"] {
            keys(&mut r, go, &mut gs);
            let ((x, y, w, h), ty, refv) = r.object_at_caret(&f, &sheet, &mut gs).expect("one at the caret");
            let at = (x + w / 2, y + h / 2);
            for reader in [None, Some(&r)] {
                let got = object_at(&live, reader, &f, at, W, &sheet, &mut gs);
                assert_eq!(got, Some(((x, y, w, h), ty.clone(), refv.clone())));
            }
            seen.push(String::from(&*refv));
            // A click there places the caret, and names it.
            let (mut m, mut insp, mut media) = (Mouse::default(), Some(Reader::new(&live, "", W).unwrap()), InlineCache::new(0));
            m.moved(at);
            let object = object_at(&live, insp.as_ref(), &f, at, W, &sheet, &mut gs);
            let mut s = Shown { frame: &mut f, h: 400, sheet: &sheet, media: &mut media };
            m.press(0, object, &mut insp, || unreachable!("one is there"), &mut s, &mut gs);
            assert!(matches!(m.release(1, &mut insp, &mut s, &mut gs), Release::Click(Some((_, _, o))) if *o == *seen[seen.len() - 1]));
            assert_eq!(insp.unwrap().i.caret().0, r.i.caret().0);
        }
        assert_eq!(seen, ["/lib/aurora", "/lib/ndb"]);
        // Beside the text, and on the shell's line, is none.
        let tail = f[f.len() - 1].1;
        for at in [(W - 1, f[0].1 + 1), (sheet.pad_x + 2, tail + 5), (5, tail + 4000)] {
            assert_eq!(object_at(&live, Some(&r), &f, at, W, &sheet, &mut gs), None, "{at:?}");
        }
    }

    /// Until the next frame nothing is known to be on the screen: a press there is on no
    /// object, freezes no view and selects nothing.
    #[test]
    fn a_press_before_the_next_frame_meets_nothing() {
        let (sheet, mut gs) = (daylight_sheet(100), GlyphSource::new_vendored(64));
        let live = told(&["aurora", "ndb"], 64);
        let mut f = frame(&live, 20, &sheet, &mut gs);
        let at = (sheet.pad_x + 5, f[0].1 + f[0].2 / 4);
        let mut there = |f: &mut Frame| {
            let (mut m, mut insp, mut media) = (Mouse::default(), None, InlineCache::new(0));
            let some = !f.is_empty();
            m.moved(at);
            let object = object_at(&live, None, f, at, W, &sheet, &mut gs);
            let mut s = Shown { frame: f, h: 400, sheet: &sheet, media: &mut media };
            let freeze = || {
                assert!(some, "a view of nothing");
                Reader::new(&live, "", W)
            };
            m.press(0, object, &mut insp, freeze, &mut s, &mut gs);
            m.moved((at.0 + 60, at.1));
            (m.release(1, &mut insp, &mut s, &mut gs), insp.is_some())
        };
        assert_eq!(there(&mut f), (Release::Selected, true), "premise: with a frame it is a drag");
        assert_eq!(there(&mut Frame::new()), (Release::Click(None), false));
    }

    #[test]
    fn a_theme_reaches_what_both_show_and_copies_nothing() {
        let (old, new) = (libhalcyon::theme::daylight_palette(), vt::Palette { fg: 0xff12_3456, ..libhalcyon::theme::daylight_palette() });
        let mut live = told(&["aurora"], 64);
        let mut r = Reader::new(&live, "", W).unwrap();
        r.keep_up(&mut live);
        let cost = r.i.cost(r.shown());
        r.remap_palette(&mut live, old, new);
        assert_eq!(r.i.cost(r.shown()), cost, "the ended blocks are shared as before");
        let inks = |t: &Transcript| t.frozen_blocks().iter().flat_map(|b| b.styles.iter().map(|s| s.fg)).collect::<Vec<_>>();
        assert!(inks(&live).contains(&new.fg) && !inks(&live).contains(&old.fg));
        assert_eq!(inks(r.shown()), inks(&live));
        assert!(r.i.tail().styles.iter().all(|s| s.fg != old.fg));
    }
}

// What a stall kept from the display, owed to it.
//
// A display command the broker refused because its engine is stalled, or one
// whose deadline passed, leaves old pixels on the display, and nothing draws
// them again of itself: a clock's last minute, a border, the end of a
// program's output. The compositor notes here what did not arrive and sends
// it once the engine answers.
//
// The rects are kept one by one, never as their hull: where the GPU composes,
// the compositor's buffer holds no client pixels, and a push of the hull of
// two borders would blank the pane between them. For the same reason a rect
// the GPU has drawn since is taken out again (`landed`).
//
// Only what a STALL kept is owed. A command the device refused is refused
// again however often it is sent.
//
// Pure: the compositor holds one, and the host tests run it.

use crate::pane::{rect_union, subtract_rects, Rect};
use alloc::vec::Vec;

/// The most rects kept one by one. More are owed as a structural pass, which
/// draws the whole screen and has every client draw.
pub const OWED_RECTS: usize = 32;

/// What became of a push.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Push {
    /// The display has it.
    Landed,
    /// A stall kept it.
    Kept,
    /// The device's own answer.
    Refused,
}

impl Push {
    /// The outcome of two parts of one push. A part a stall kept is worth
    /// sending the whole again.
    pub fn worse(self, o: Push) -> Push {
        match (self, o) {
            (Push::Kept, _) | (_, Push::Kept) => Push::Kept,
            (Push::Refused, _) | (_, Push::Refused) => Push::Refused,
            _ => Push::Landed,
        }
    }
}

#[derive(Debug, Default)]
pub struct Owed {
    push: Vec<Rect>,
    whole: bool,
    show: Option<Rect>,
    direct: Option<u32>,
}

/// What the composed screen is owed.
#[derive(Debug, PartialEq)]
pub enum Debt {
    /// A structural pass.
    Whole,
    /// The rects of the buffer to upload, and the one to flush alone: its
    /// pixels are in the resource and the display has not been told.
    Rects(Vec<Rect>, Option<Rect>),
}

impl Owed {
    pub const fn new() -> Self {
        Owed { push: Vec::new(), whole: false, show: None, direct: None }
    }

    /// The buffer's `r` was not uploaded.
    pub fn push(&mut self, r: Rect) {
        if r.is_empty() || self.whole || self.push.iter().any(|&p| r.intersect(p) == r) {
            return;
        }
        self.push.retain(|&p| p.intersect(r) != p);
        if self.push.len() == OWED_RECTS {
            self.whole();
            return;
        }
        self.push.push(r);
    }

    /// The whole screen was not uploaded after a structural repaint.
    pub fn whole(&mut self) {
        self.push.clear();
        self.show = None;
        self.whole = true;
    }

    /// The resource's `r` was not flushed. A flush of more than was drawn
    /// shows only what the resource holds, so these are kept as their hull.
    pub fn show(&mut self, r: Rect) {
        if !r.is_empty() && !self.whole {
            self.show = Some(rect_union(self.show.unwrap_or(Rect::ZERO), r));
        }
    }

    /// Client resource `res`, scanned directly, was not flushed.
    pub fn direct(&mut self, res: u32) {
        self.direct = Some(res);
    }

    /// The resource's `r` holds newer pixels than those owed: an upload
    /// arrived, or the GPU drew there.
    pub fn landed(&mut self, r: Rect) {
        if self.push.iter().all(|p| p.intersect(r).is_empty()) {
            return;
        }
        let mut left: Vec<Rect> = Vec::new();
        for &p in &self.push {
            left.extend(subtract_rects(p, &[r]));
        }
        self.push = left;
        if self.push.len() > OWED_RECTS {
            self.whole();
        }
    }

    /// The composed screen is owed nothing: it was drawn and pushed whole, or
    /// it is another one.
    pub fn settled(&mut self) {
        self.push.clear();
        self.show = None;
        self.whole = false;
    }

    pub fn owes_composed(&self) -> bool {
        self.whole || self.show.is_some() || !self.push.is_empty()
    }

    /// Does the display show other pixels at `r` than it should?
    pub fn owes_at(&self, r: Rect) -> bool {
        self.whole || self.push.iter().chain(&self.show).any(|p| !p.intersect(r).is_empty())
    }

    /// Is a flush owed to `res`, the resource the device scans?
    pub fn owes_direct(&self, res: u32) -> bool {
        self.direct == Some(res)
    }

    /// Take what the composed screen is owed, to be sent now.
    pub fn take_composed(&mut self) -> Debt {
        let d = if self.whole {
            Debt::Whole
        } else {
            Debt::Rects(core::mem::take(&mut self.push), self.show)
        };
        self.settled();
        d
    }

    pub fn take_direct(&mut self) -> Option<u32> {
        self.direct.take()
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const fn r(x: u32, y: u32, w: u32, h: u32) -> Rect {
        Rect { x, y, w, h }
    }

    #[test]
    fn two_borders_are_owed_as_two_borders() {
        let mut o = Owed::new();
        o.push(r(0, 0, 800, 4));
        o.push(r(0, 596, 800, 4));
        assert!(o.owes_composed());
        // The pane between them is in neither: its pixels are not the buffer's.
        assert_eq!(o.take_composed(), Debt::Rects(alloc::vec![r(0, 0, 800, 4), r(0, 596, 800, 4)], None));
        assert!(!o.owes_composed(), "taken");
    }

    #[test]
    fn a_place_is_owed_by_a_push_a_flush_or_the_whole_screen() {
        let card = r(100, 100, 200, 200);
        let mut o = Owed::new();
        assert!(!o.owes_at(card));
        o.push(r(0, 0, 800, 4));
        o.show(r(300, 100, 50, 50));
        assert!(!o.owes_at(card), "both are beside it");
        o.push(r(299, 299, 10, 10));
        assert!(o.owes_at(card));
        o.landed(r(299, 299, 1, 1));
        assert!(!o.owes_at(card), "what is left of the push is beside it");
        o.show(r(90, 90, 11, 11));
        assert!(o.owes_at(card), "uploaded and not flushed");
        o.settled();
        assert!(!o.owes_at(card));
        o.whole();
        assert!(o.owes_at(card));
    }

    #[test]
    fn a_rect_inside_another_is_owed_once() {
        let mut o = Owed::new();
        o.push(r(10, 10, 5, 5));
        o.push(r(0, 0, 100, 100));
        o.push(r(20, 20, 5, 5));
        o.push(Rect::ZERO);
        assert_eq!(o.take_composed(), Debt::Rects(alloc::vec![r(0, 0, 100, 100)], None));
    }

    #[test]
    fn what_the_gpu_drew_since_is_not_pushed_over() {
        let mut o = Owed::new();
        o.push(r(0, 0, 100, 100));
        o.landed(r(0, 0, 100, 60));
        o.landed(r(500, 500, 9, 9));
        assert_eq!(o.take_composed(), Debt::Rects(alloc::vec![r(0, 60, 100, 40)], None));
        o.push(r(0, 0, 100, 100));
        o.landed(r(0, 0, 100, 100));
        assert!(!o.owes_composed(), "nothing of it is left");
    }

    #[test]
    fn too_many_rects_are_a_structural_pass() {
        let mut o = Owed::new();
        for i in 0..OWED_RECTS as u32 {
            o.push(r(i * 10, 0, 5, 5));
        }
        assert!(matches!(o.take_composed(), Debt::Rects(v, None) if v.len() == OWED_RECTS), "as many as fit");
        for i in 0..=OWED_RECTS as u32 {
            o.push(r(i * 10, 0, 5, 5));
        }
        // An upload that arrives does not pay for the rest.
        o.landed(r(0, 0, 4000, 5));
        assert!(o.owes_composed());
        assert_eq!(o.take_composed(), Debt::Whole);
        assert!(!o.owes_composed());
    }

    #[test]
    fn a_hole_can_split_more_rects_than_are_kept() {
        let mut o = Owed::new();
        for i in 0..OWED_RECTS as u32 {
            o.push(r(0, i * 10, 100, 5));
        }
        o.landed(r(40, 0, 10, 4000));
        assert_eq!(o.take_composed(), Debt::Whole);
    }

    #[test]
    fn a_flush_is_owed_as_a_hull_and_a_pushed_screen_settles_all() {
        let mut o = Owed::new();
        o.show(r(0, 0, 10, 10));
        o.show(r(90, 90, 10, 10));
        assert_eq!(o.take_composed(), Debt::Rects(Vec::new(), Some(r(0, 0, 100, 100))));
        o.show(r(0, 0, 10, 10));
        o.push(r(0, 0, 10, 10));
        o.settled();
        assert!(!o.owes_composed());
        o.whole();
        o.show(r(0, 0, 10, 10));
        o.push(r(0, 0, 10, 10));
        assert_eq!(o.take_composed(), Debt::Whole, "a whole screen covers both");
    }

    #[test]
    fn a_part_a_stall_kept_owes_the_whole_push() {
        use Push::*;
        assert_eq!(Landed.worse(Landed), Landed);
        assert_eq!(Refused.worse(Landed), Refused);
        assert_eq!(Kept.worse(Refused), Kept);
        assert_eq!(Landed.worse(Kept), Kept);
    }

    #[test]
    fn a_direct_flush_is_owed_to_the_resource_scanned() {
        let mut o = Owed::new();
        o.direct(7);
        assert!(o.owes_direct(7) && !o.owes_direct(8) && !o.owes_composed());
        o.settled();
        assert!(o.owes_direct(7), "the composed screen's settling is not its own");
        assert_eq!(o.take_direct(), Some(7));
        assert!(!o.owes_direct(7));
    }
}

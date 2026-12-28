//! The free space of the device's host-visible window, as byte offsets. Host
//! objects come in every size up to `limits::CTX_HOSTMEM_MAX`, so a freed extent
//! joins its neighbours: a window that holds nothing is one extent again,
//! whatever it held before.
//!
//! The places of one program touch at most `limits::WINDOW_QUARTERS` of the window's
//! four quarters. A bound on its bytes alone would let it lay small places all over the
//! window and leave nobody else a long run; this way a whole quarter has nothing of it.
use alloc::vec::Vec;
use core::cmp::Reverse;
use crate::limits::WINDOW_QUARTERS;
const PAGE: u64 = 4096;
#[derive(Clone, Copy)]
struct Place { offset: u64, size: u64, payer: u64 }
pub struct Extents {
    /// (offset, size), page-granular, by offset; no two overlap or touch.
    free: Vec<(u64, u64)>,
    live: Vec<Place>,
    len: u64,
}
fn pages(size: u64) -> Option<u64> { Some(size.checked_add(PAGE - 1)? & !(PAGE - 1)) }
/// How much of `a` lies in `b`, both as (start, end).
fn overlap(a: (u64, u64), b: (u64, u64)) -> u64 { a.1.min(b.1).saturating_sub(a.0.max(b.0)) }
impl Extents {
    pub fn new(len: u64) -> Self {
        let len = len & !(PAGE - 1);
        Self { free: if len == 0 { Vec::new() } else { alloc::vec![(0, len)] }, live: Vec::new(), len }
    }
    pub fn len(&self) -> u64 { self.len }
    /// Where the quarters `first` to `last` start and end.
    fn quarters(&self, first: u64, last: u64) -> (u64, u64) {
        let one = self.len / 4 & !(PAGE - 1);
        (one * first, if last == 3 { self.len } else { one * (last + 1) })
    }
    /// The quarters that the places of `payer` touch, a bit for each.
    fn touched(&self, payer: u64) -> u8 {
        (0..4).filter(|&q| self.live.iter().any(|p| p.payer == payer
            && overlap((p.offset, p.offset + p.size), self.quarters(q, q)) != 0)).fold(0, |m, q| m | 1 << q)
    }
    /// The lowest place in the quarters that the program is in already, or else in as few
    /// new ones as will do. Small places of many programs lie together at the low end that
    /// way, and the long runs above them. A place that opens several quarters takes those
    /// with the most free space, for the program's next ones have to fit in there too.
    fn place(&self, size: u64, payer: u64) -> Option<u64> {
        let mine = self.touched(payer);
        (0..4u64).flat_map(|first| (first..4).map(move |last| (first, last))).filter_map(|(first, last)| {
            let run = (first..=last).fold(0u8, |m, q| m | 1 << q);
            if (mine | run).count_ones() > WINDOW_QUARTERS { return None; }
            let (from, to) = self.quarters(first, last);
            let at = self.free.iter().find_map(|&(o, s)| {
                let at = o.max(from);
                (at.checked_add(size)? <= (o + s).min(to)).then_some(at)
            })?;
            let new = (run & !mine).count_ones();
            let room = if new > 1 { self.free.iter().map(|&(o, s)| overlap((o, o + s), (from, to))).sum() } else { 0u64 };
            Some((new, Reverse(room), at))
        }).min().map(|(_, _, at)| at)
    }
    /// A place of `size` bytes, rounded up to pages, for `payer`, the program that it is
    /// charged to; the compositor (0) gets the lowest there is. None when there is none.
    pub fn alloc(&mut self, size: u64, payer: u64) -> Option<u64> {
        let size = pages(size).filter(|&s| s != 0)?;
        // n places leave at most n + 1 free extents: room for them now, so no free
        // ever needs memory.
        self.free.try_reserve((self.live.len() + 2).saturating_sub(self.free.len())).ok()?;
        self.live.try_reserve(1).ok()?;
        let offset = if payer == 0 { self.free.iter().find(|f| f.1 >= size)?.0 } else { self.place(size, payer)? };
        let i = self.free.partition_point(|&(o, _)| o <= offset) - 1;
        let (from, end) = (self.free[i].0, self.free[i].0 + self.free[i].1);
        let after = (offset + size, end - offset - size);
        match (offset > from, after.1 != 0) {
            (false, false) => { self.free.remove(i); }
            (false, true) => self.free[i] = after,
            (true, more) => {
                self.free[i].1 = offset - from;
                if more { self.free.insert(i + 1, after); }
            }
        }
        self.live.push(Place { offset, size, payer });
        Some(offset)
    }
    /// Give back what `alloc(size)` answered. False, with nothing changed, for anything
    /// else: it would be handed out twice, or name nothing.
    pub fn free(&mut self, offset: u64, size: u64) -> bool {
        let Some(size) = pages(size) else { return false };
        let Some(live) = self.live.iter().position(|p| p.offset == offset && p.size == size) else { return false };
        self.live.swap_remove(live);
        let i = self.free.partition_point(|&(o, _)| o < offset);
        let joins_before = i > 0 && self.free[i - 1].0 + self.free[i - 1].1 == offset;
        match self.free.get(i).copied().filter(|&(o, _)| o == offset + size) {
            Some((_, s)) if joins_before => { self.free[i - 1].1 += size + s; self.free.remove(i); }
            Some((_, s)) => self.free[i] = (offset, size + s),
            None if joins_before => self.free[i - 1].1 += size,
            None => self.free.insert(i, (offset, size)),
        }
        true
    }
}
#[cfg(test)]
mod tests {
    use super::*;
    const MIB: u64 = 1 << 20;
    #[test]
    fn a_window_that_holds_nothing_is_one_extent_again() {
        let mut w = Extents::new(256 * MIB);
        for size in [MIB, MIB + PAGE, 3 * PAGE] {
            let all: Vec<u64> = (0..190).map(|_| w.alloc(size, 0).unwrap()).collect();
            // Freed in three interleaved runs, so each kind of join happens.
            for run in 0..3 { for &o in all.iter().skip(run).step_by(3) { assert!(w.free(o, size)); } }
            assert_eq!(w.free, [(0, 256 * MIB)]);
        }
        assert_eq!(w.alloc(256 * MIB, 0), Some(0));
    }
    #[test]
    fn live_extents_never_overlap() {
        let mut w = Extents::new(64 * PAGE);
        let mut live: Vec<(u64, u64)> = Vec::new();
        let mut x = 1u64;
        for _ in 0..4000 {
            x = x.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407);
            let r = x >> 33;
            if r & 1 == 0 {
                let size = (r / 2 % 9 + 1) * PAGE - r % 5;
                let payer = r / 32 % 4;
                if let Some(o) = w.alloc(size, payer) {
                    let whole = pages(size).unwrap();
                    assert!(o + whole <= 64 * PAGE && live.iter().all(|&(p, s)| o + whole <= p || p + pages(s).unwrap() <= o));
                    live.push((o, size));
                }
            } else if !live.is_empty() {
                let (o, size) = live.swap_remove(r as usize % live.len());
                assert!(w.free(o, size));
            }
            let held: u64 = live.iter().map(|&(_, s)| pages(s).unwrap()).sum();
            assert_eq!(w.free.iter().map(|&(_, s)| s).sum::<u64>() + held, 64 * PAGE);
            assert!(w.free.windows(2).all(|p| p[0].0 + p[0].1 < p[1].0));
            assert!((1..4).all(|payer| w.touched(payer).count_ones() <= WINDOW_QUARTERS));
        }
    }
    /// S29-711: 111 places of 32.4 MiB in all could leave the others no run over 5.5 MiB.
    #[test]
    fn whatever_one_program_does_a_quarter_is_there_in_one_run() {
        let mut x = 7u64;
        let mut next = || { x = x.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407); x >> 33 };
        for round in 0..60 {
            let mut w = Extents::new(256 * MIB);
            // The other program may have something small already, anywhere the first gets it to.
            let small = (round % 3 == 0).then(|| w.alloc(MIB, 2).unwrap());
            let mut live: Vec<(u64, u64)> = Vec::new();
            for _ in 0..700 {
                let size = [PAGE, 300 * 1024, MIB, 9 * MIB, 40 * MIB][(next() % 5) as usize];
                match w.alloc(size, 1) {
                    Some(o) => live.push((o, size)),
                    // It keeps the small ones: those cost it least and cut up the most.
                    None => live.retain(|&(o, s)| s < MIB && next() % 4 != 0 || !w.free(o, s)),
                }
            }
            if small.is_some() { assert!(w.alloc(63 * MIB, 2).is_some(), "round {round}"); }
            else { assert!(w.alloc(64 * MIB, 2).is_some(), "round {round}"); }
        }
    }
    #[test]
    fn a_program_gets_its_share_beside_a_small_one() {
        for (one, places, quarters) in [(192 * MIB, 1, 0b1110), (64 * MIB, 3, 0b1110), (MIB, 191, 0b0111)] {
            let mut w = Extents::new(256 * MIB);
            assert_eq!(w.alloc(MIB, 2), Some(0));
            for i in 0..places { assert!(w.alloc(one, 1).is_some(), "place {i} of {one}"); }
            assert_eq!(w.touched(1), quarters);
            assert_eq!(w.alloc(PAGE, 1), None, "with a quarter free");
            assert!(w.alloc(63 * MIB, 2).is_some());
        }
    }
    #[test]
    fn small_places_lie_together() {
        let mut w = Extents::new(256 * MIB);
        for i in 0..8 { assert_eq!(w.alloc(MIB, i), Some(i * MIB)); }
        assert_eq!(w.alloc(150 * MIB, 9), Some(64 * MIB));
        assert_eq!(w.alloc(40 * MIB, 9), Some(214 * MIB), "a program goes on where it is");
        assert_eq!(w.alloc(40 * MIB, 8), Some(8 * MIB), "and one with nothing begins low");
        let mut w = Extents::new(256 * MIB);
        assert_eq!((w.alloc(64 * MIB, 1), w.alloc(MIB, 2)), (Some(0), Some(64 * MIB)));
        assert!(w.free(0, 64 * MIB));
        assert_eq!(w.alloc(MIB, 2), Some(65 * MIB), "though there is room lower down");
        // The last quarter has the pages that four do not share evenly.
        assert_eq!(Extents::new(7 * PAGE).alloc(4 * PAGE, 1), Some(3 * PAGE));
    }
    #[test]
    fn a_place_given_back_opens_its_quarter_again() {
        let mut w = Extents::new(256 * MIB);
        let all: Vec<u64> = (0..3).map(|_| w.alloc(64 * MIB, 1).unwrap()).collect();
        assert_eq!((w.alloc(PAGE, 1), w.touched(1)), (None, 0b0111));
        assert!(w.free(all[1], 64 * MIB));
        assert_eq!(w.touched(1), 0b0101);
        assert_eq!(w.alloc(63 * MIB, 1), Some(64 * MIB), "of two that are empty, the lower");
        assert_eq!(w.alloc(2 * MIB, 1), None, "it does not fit there, and the last one is the others'");
        assert_eq!(w.alloc(MIB, 1), Some(127 * MIB));
    }
    #[test]
    fn what_is_free_is_not_freed_again() {
        let mut w = Extents::new(16 * PAGE);
        let (a, b) = (w.alloc(4 * PAGE, 0).unwrap(), w.alloc(4 * PAGE, 0).unwrap());
        assert!(w.free(a, 4 * PAGE));
        let was = w.free.clone();
        assert!(!w.free(a, 4 * PAGE) && !w.free(a, PAGE) && !w.free(b, 5 * PAGE) && !w.free(16 * PAGE, PAGE));
        assert!(!w.free(u64::MAX - PAGE, 2 * PAGE) && !w.free(b, 0));
        assert_eq!(w.free, was);
        assert!(w.free(b, 4 * PAGE));
        for payer in [0, 1] { assert_eq!((w.alloc(0, payer), w.alloc(u64::MAX, payer), w.alloc(17 * PAGE, payer)), (None, None, None)); }
    }
}

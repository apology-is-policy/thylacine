//! The device's host-visible window. It is addresses and no memory, so it may be far larger
//! than what programs hold in it, and then each program has a part of its own: where one
//! leaves its places, and what it leaves between them, is nobody else's loss.
use crate::extents::{pages, Extents};
use alloc::vec::Vec;

/// A program holds `limits::CTX_HOSTMEM_MAX` of the window at most. In more than twice that,
/// what it gave back seldom lies so scattered that a long place finds no room.
pub const PART: u64 = 512 * 1024 * 1024;

/// Where in its part a resource's bytes lie, in whole pages, and the program they are for.
struct Place { at: u64, size: u64, payer: u64, resource: u32 }

struct Part { space: Extents, places: Vec<Place> }
impl Part {
    fn held(&self) -> u64 { self.places.iter().map(|p| p.size).sum() }
    fn has(&self, payer: u64) -> bool { self.places.iter().any(|p| p.payer == payer) }
}

pub struct Window {
    parts: Vec<Part>,
    len: u64,
}
impl Window {
    /// Parts of `PART`, the last with what is over; a window with less than two is one.
    pub fn new(len: u64) -> Self {
        let n = (len / PART).max(1);
        let parts = (0..n)
            .map(|i| if i + 1 < n { PART } else { len - i * PART })
            .map(|len| Part { space: Extents::new(len), places: Vec::new() })
            .collect();
        Self { parts, len }
    }
    pub fn len(&self) -> u64 { self.len }
    /// The part that `payer` has places in, or an empty one. With more programs than parts
    /// some share: the newcomer goes where the least is held.
    fn part_of(&self, payer: u64) -> usize {
        let find = |f: &dyn Fn(&Part) -> bool| self.parts.iter().position(f);
        find(&|p| p.has(payer))
            .or_else(|| find(&|p| p.places.is_empty()))
            .unwrap_or_else(|| (0..self.parts.len()).min_by_key(|&i| self.parts[i].held()).unwrap_or(0))
    }
    /// A place of `size` bytes, rounded up to pages, for `resource` of `payer` (`texture::payer`):
    /// the lowest that fits in its part. None when none does.
    pub fn alloc(&mut self, size: u64, payer: u64, resource: u32) -> Option<u64> {
        let size = pages(size)?;
        let i = self.part_of(payer);
        let part = self.parts.get_mut(i)?;
        part.places.try_reserve(1).ok()?;
        let at = part.space.alloc(size)?;
        part.places.push(Place { at, size, payer, resource });
        Some(i as u64 * PART + at)
    }
    /// Whether `size` bytes would fit once `payer` has back the places of the resources that
    /// `coming` names. Only then is there anything to wait for.
    pub fn fits_once(&self, size: u64, payer: u64, coming: &dyn Fn(u32) -> bool) -> bool {
        let (Some(size), Some(part)) = (pages(size), self.parts.get(self.part_of(payer))) else { return false };
        let mut kept: Vec<(u64, u64)> = part.places.iter()
            .filter(|p| !(p.payer == payer && coming(p.resource))).map(|p| (p.at, p.size)).collect();
        kept.sort_unstable();
        let mut from = 0;
        for (at, held) in kept {
            if at - from >= size { return true; }
            from = at + held;
        }
        part.space.len() - from >= size
    }
    /// Give back what `alloc(size, ..)` answered. False, with nothing changed, for anything else.
    pub fn free(&mut self, offset: u64, size: u64) -> bool {
        let i = ((offset / PART) as usize).min(self.parts.len().saturating_sub(1));
        let (Some(part), Some(size)) = (self.parts.get_mut(i), pages(size)) else { return false };
        let at = offset - i as u64 * PART;
        let Some(k) = part.places.iter().position(|p| (p.at, p.size) == (at, size)) else { return false };
        if !part.space.free(at, size) { return false; }
        part.places.swap_remove(k);
        true
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    const MIB: u64 = 1 << 20;
    const SHARE: u64 = crate::limits::CTX_HOSTMEM_MAX;
    /// One program makes and gives back places of every size inside its share, and leaves small
    /// ones where it likes. Whenever another asks, it has a part without any of them.
    #[test]
    fn what_one_program_leaves_is_not_in_anothers_way() {
        let mut w = Window::new(8 * PART);
        let mut x = 7u64;
        let mut live: Vec<(u64, u64)> = Vec::new();
        let mut small: Vec<u64> = Vec::new();
        for round in 0..3000 {
            x = x.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407);
            let r = x >> 33;
            let held: u64 = live.iter().map(|p| p.1).sum();
            let size = if r & 3 == 0 { 4096 } else { (r / 4 % 60 + 1) * MIB };
            if r & 4 == 0 && held + size <= SHARE {
                if let Some(o) = w.alloc(size, 1, 0) { live.push((o, size)); }
            } else if !live.is_empty() {
                // The small ones stay longest.
                let k = (0..live.len()).max_by_key(|&k| live[k].1).unwrap();
                let (o, size) = live.swap_remove(k);
                assert!(w.free(o, size));
            }
            if round % 100 == 0 { small.push(w.alloc(MIB, 2, 0).unwrap()); }
            let rest = SHARE - small.len() as u64 * MIB;
            let o = w.alloc(rest, 2, 0).expect("the other program's whole share in one place");
            assert!(live.iter().all(|&(p, _)| p / PART != o / PART), "round {round}: both in one part");
            assert!(small.iter().all(|&p| p / PART == o / PART), "round {round}: one program in two");
            assert!(w.free(o, rest));
        }
    }
    #[test]
    fn a_program_stays_in_its_part_and_leaves_it_empty() {
        let mut w = Window::new(4 * PART);
        let first: Vec<u64> = (1..=4).map(|p| w.alloc(MIB, p, 0).unwrap()).collect();
        assert_eq!(first, [0, PART, 2 * PART, 3 * PART]);
        assert_eq!(w.alloc(3 * MIB, 3, 0), Some(2 * PART + MIB));
        // A fifth goes where the least is held, and stays there.
        assert!(w.alloc(MIB, 1, 0).is_some() && w.alloc(MIB, 2, 0).is_some());
        assert_eq!((w.alloc(MIB, 5, 0), w.alloc(9 * MIB, 5, 0)), (Some(3 * PART + MIB), Some(3 * PART + 2 * MIB)));
        // The part of one that has gone is the next one's.
        assert!(w.free(2 * PART, MIB) && w.free(2 * PART + MIB, 3 * MIB));
        assert_eq!(w.alloc(MIB, 6, 0), Some(2 * PART));
    }
    #[test]
    fn a_small_window_is_one_part() {
        for len in [256 * MIB, 2 * PART - 4096] {
            let mut w = Window::new(len);
            assert_eq!((w.alloc(MIB, 1, 0), w.alloc(MIB, 2, 0), w.alloc(len - 2 * MIB, 3, 0)), (Some(0), Some(MIB), Some(2 * MIB)));
            assert_eq!((w.alloc(1, 1, 0), w.len()), (None, len));
        }
        // What is over is the last part's.
        let mut w = Window::new(2 * PART + 7 * MIB);
        assert_eq!((w.alloc(PART, 1, 0), w.alloc(PART + 7 * MIB, 2, 0)), (Some(0), Some(PART)));
        assert!(w.free(PART, PART + 7 * MIB));
        assert_eq!(Window::new(0).alloc(1, 1, 0), None);
    }
    #[test]
    fn there_is_something_to_wait_for_only_if_the_place_would_do() {
        let mut w = Window::new(16 * MIB);
        for (id, (size, payer)) in [(4, 1), (4, 2), (4, 1), (3, 1)].into_iter().enumerate() {
            assert!(w.alloc(size * MIB, payer, id as u32).is_some());
        }
        let would = |size: u64, coming: &[u32]| w.fits_once(size, 1, &|id| coming.contains(&id));
        assert_eq!([would(MIB, &[]), would(MIB + 1, &[])], [true, false]);
        assert_eq!([would(4 * MIB, &[0]), would(4 * MIB + 1, &[0])], [true, false], "the first place, up to the other's");
        assert_eq!([would(8 * MIB, &[2, 3]), would(8 * MIB + 1, &[0, 2, 3])], [true, false], "two that touch and the end");
        assert!(!would(5 * MIB, &[1]), "another's place is not waited for");
        assert!(!would(u64::MAX, &[0, 2, 3]));
        // Who has nothing yet is asked about the part it would get.
        assert!(Window::new(2 * PART).fits_once(PART, 7, &|_| false));
    }
    #[test]
    fn only_what_was_given_is_taken_back() {
        let mut w = Window::new(2 * PART);
        let (a, b) = (w.alloc(MIB, 1, 0).unwrap(), w.alloc(MIB, 2, 0).unwrap());
        assert!(!w.free(a, 2 * MIB) && !w.free(a + 4096, MIB) && !w.free(b + MIB, MIB) && !w.free(u64::MAX, MIB) && !w.free(3 * PART, MIB));
        assert!(w.free(a, MIB) && !w.free(a, MIB) && w.free(b, MIB) && !w.free(b, MIB));
        assert_eq!(w.alloc(PART, 9, 0), Some(0));
    }
}

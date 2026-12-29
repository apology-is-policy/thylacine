//! The device's host-visible window: where in it each resource's bytes lie, and for which program.
//! It is addresses and no memory, so it is made far larger than what programs may hold in it
//! (`hostmem=4G`). A program that leaves small places wherever it can spoils more than its share:
//! 1056 MiB with 192 in four contexts, in the worst order found. Four programs with a context each,
//! as many as the compositor serves, leave 375 MiB in one run, near two shares. A window of 256 MiB
//! can be left without a long run (S29-711).
use alloc::vec::Vec;

const PAGE: u64 = 4096;
/// In whole pages. None for nothing, and for what no u64 can say.
fn pages(size: u64) -> Option<u64> { Some(size.checked_add(PAGE - 1)? & !(PAGE - 1)).filter(|&s| s != 0) }

struct Place { at: u64, size: u64, payer: u64, resource: u32 }

pub struct Window {
    /// By offset; no two overlap.
    places: Vec<Place>,
    len: u64,
}
impl Window {
    pub fn new(len: u64) -> Self { Self { places: Vec::new(), len: len & !(PAGE - 1) } }
    pub fn len(&self) -> u64 { self.len }
    /// The free runs, (offset, size) in order, as they are without the places that are `gone`.
    fn runs<'a>(&'a self, gone: impl Fn(&Place) -> bool + 'a) -> impl Iterator<Item = (u64, u64)> + 'a {
        let mut from = 0;
        self.places.iter().filter(move |p| !gone(p)).map(|p| (p.at, p.size))
            .chain(core::iter::once((self.len, 0)))
            .map(move |(at, size)| {
                let run = (from, at - from);
                from = at + size;
                run
            })
    }
    /// The lowest place that fits `size` bytes, rounded up to pages, for `resource` of `payer`
    /// (`texture::payer`). None when none does.
    pub fn alloc(&mut self, size: u64, payer: u64, resource: u32) -> Option<u64> {
        let size = pages(size)?;
        self.places.try_reserve(1).ok()?;
        let (at, _) = self.runs(|_| false).find(|&(_, run)| run >= size)?;
        let i = self.places.partition_point(|p| p.at < at);
        self.places.insert(i, Place { at, size, payer, resource });
        Some(at)
    }
    /// Whether `payer` has a place for `size` bytes once what it gave back is gone: the resources
    /// that `coming` names. The place of one of them may be free here already.
    pub fn would_fit(&self, size: u64, payer: u64, coming: impl Fn(u32) -> bool) -> bool {
        let Some(size) = pages(size) else { return false };
        self.runs(|p| p.payer == payer && coming(p.resource)).any(|(_, run)| run >= size)
    }
    /// The same for one who was just refused a place here: worth asking again only while a place of
    /// its own is still to go. Nobody waits for another's.
    pub fn worth_waiting(&self, size: u64, payer: u64, coming: impl Fn(u32) -> bool) -> bool {
        self.places.iter().any(|p| p.payer == payer && coming(p.resource)) && self.would_fit(size, payer, coming)
    }
    /// Give back what `alloc(size, ..)` answered. False, with nothing changed, for anything else.
    pub fn free(&mut self, offset: u64, size: u64) -> bool {
        let Some(size) = pages(size) else { return false };
        let Some(i) = self.places.iter().position(|p| (p.at, p.size) == (offset, size)) else { return false };
        self.places.remove(i);
        true
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    const MIB: u64 = 1 << 20;
    const SHARE: u64 = crate::limits::CTX_HOSTMEM_MAX;
    fn free_bytes(w: &Window) -> u64 { w.runs(|_| false).map(|r| r.1).sum() }
    fn longest(w: &Window) -> u64 { w.runs(|_| false).map(|r| r.1).max().unwrap() }

    #[test]
    fn a_window_that_holds_nothing_is_one_run_again() {
        let mut w = Window::new(256 * MIB + 5);
        assert_eq!(w.len(), 256 * MIB);
        for size in [MIB, MIB + PAGE, 3 * PAGE] {
            let all: Vec<u64> = (0..190).map(|_| w.alloc(size, 1, 0).unwrap()).collect();
            for run in 0..3 { for &o in all.iter().skip(run).step_by(3) { assert!(w.free(o, size)); } }
            assert_eq!(longest(&w), 256 * MIB);
        }
        assert_eq!((w.alloc(256 * MIB, 1, 0), w.alloc(1, 1, 0)), (Some(0), None));
    }
    #[test]
    fn places_never_overlap_and_the_lowest_is_given() {
        let mut w = Window::new(64 * PAGE);
        let mut live: Vec<(u64, u64)> = Vec::new();
        let mut x = 1u64;
        for _ in 0..4000 {
            x = x.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407);
            let r = x >> 33;
            let clear = |live: &[(u64, u64)], o: u64, s: u64| o + s <= 64 * PAGE && live.iter().all(|&(p, t)| o + s <= p || p + t <= o);
            if r & 1 == 0 {
                let size = (r / 2 % 9 + 1) * PAGE;
                let lowest = (0..64).map(|i| i * PAGE).find(|&o| clear(&live, o, size));
                assert_eq!(w.alloc(size - r % 5, 1, 0), lowest);
                if let Some(o) = lowest { live.push((o, size)); }
            } else if !live.is_empty() {
                let (o, size) = live.swap_remove(r as usize % live.len());
                assert!(w.free(o, size - r % 5));
            }
            assert_eq!(free_bytes(&w) + live.iter().map(|&(_, s)| s).sum::<u64>(), 64 * PAGE);
        }
    }
    #[test]
    fn only_what_was_given_is_taken_back() {
        let mut w = Window::new(16 * PAGE);
        let (a, b) = (w.alloc(4 * PAGE, 1, 0).unwrap(), w.alloc(4 * PAGE, 2, 0).unwrap());
        for (o, s) in [(a, PAGE), (a, 8 * PAGE), (a + PAGE, 3 * PAGE), (b, 5 * PAGE), (b + 4 * PAGE, PAGE),
                       (16 * PAGE, PAGE), (u64::MAX - PAGE, 2 * PAGE), (b, 0)] {
            assert!(!w.free(o, s), "{o:#x}, {s:#x}");
        }
        assert!(w.free(a, 4 * PAGE) && !w.free(a, 4 * PAGE) && w.free(b, 4 * PAGE));
        assert_eq!((w.alloc(0, 1, 0), w.alloc(u64::MAX, 1, 0), w.alloc(17 * PAGE, 1, 0)), (None, None, None));
        assert_eq!((Window::new(0).alloc(1, 1, 0), longest(&w)), (None, 16 * PAGE));
    }
    /// Pairs of a hole and a small place that no hole before it could take, so that each pair lies
    /// behind all others; then the holes are given back, and longer ones follow. All in one share.
    fn scatter(w: &mut Window) {
        let (mut held, mut small) = (0, PAGE);
        for hole in [MIB / 16, MIB / 2, 4 * MIB, 24 * MIB, 32 * MIB, 40 * MIB] {
            let mut holes = Vec::new();
            while held + hole + small <= SHARE {
                holes.push(w.alloc(hole, 1, 0).unwrap());
                w.alloc(small, 1, 0).unwrap();
                held += hole + small;
            }
            for o in holes {
                assert!(w.free(o, hole));
                held -= hole;
            }
            small = hole + PAGE;
        }
    }
    #[test]
    fn behind_what_one_program_scatters_a_large_window_is_whole() {
        let mut w = Window::new(4096 * MIB);
        scatter(&mut w);
        let reach = w.places.last().map(|p| p.at + p.size).unwrap();
        assert!((800 * MIB..900 * MIB).contains(&reach), "{} MiB", reach / MIB);
        assert_eq!(longest(&w), 4096 * MIB - reach);
        // Control: 24 pages of small places are enough to spoil a window of 256 MiB.
        let mut w = Window::new(256 * MIB);
        let holes: Vec<u64> = (0..8).map(|_| (w.alloc(23 * MIB, 1, 0).unwrap(), w.alloc(MIB, 1, 0)).0).collect();
        for o in holes { assert!(w.free(o, 23 * MIB)); }
        assert_eq!(longest(&w), 64 * MIB);
    }
    /// Whatever a program makes and gives back inside its share, it has a place in a large window.
    #[test]
    fn a_program_alone_is_never_without_a_place() {
        let mut w = Window::new(4096 * MIB);
        let mut x = 7u64;
        let mut live: Vec<(u64, u64)> = Vec::new();
        for _ in 0..20000 {
            x = x.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407);
            let r = x >> 33;
            let held: u64 = live.iter().map(|p| p.1).sum();
            let size = PAGE << (r % 16);
            if r >> 20 & 3 != 0 && held + size <= SHARE {
                live.push((w.alloc(size, 1, 0).expect("room for its share"), size));
            } else if !live.is_empty() {
                // The small ones stay longest.
                let k = (0..live.len()).max_by_key(|&k| live[k].1).unwrap();
                let (o, size) = live.swap_remove(k);
                assert!(w.free(o, size));
            }
        }
    }
    /// The device lets go of a ring's place at once and of its number at the next look, so the ledger
    /// has the bytes a little longer than the window.
    #[test]
    fn a_place_that_is_back_before_its_bytes_is_waited_for() {
        use crate::objects::{Kind, Objects, Room};
        let (mut w, mut o) = (Window::new(256 * MIB), Objects::default());
        o.reserve_context(1, 3, 7).unwrap();
        o.reserve_window(1, 9, 3, 160 * MIB).unwrap();
        let at = w.alloc(160 * MIB, 7, 9).unwrap();
        o.retire(1, 9, Kind::Resource).unwrap();
        assert!(w.free(at, 160 * MIB));
        let nine = |id: u32| id == 9;
        assert_eq!(o.window_room(3, 160 * MIB, SHARE, &nine), Room::Later, "its bytes are still counted");
        assert!(w.would_fit(160 * MIB, 7, nine), "and there is a place: the next look has both");
        assert!(!w.worth_waiting(160 * MIB, 7, nine), "one who was refused a place has none of its own to wait for");
        // Control: others' places leave no such run, and then there is nothing to wait for.
        w.alloc(100 * MIB, 8, 1).unwrap();
        w.alloc(100 * MIB, 8, 2).unwrap();
        assert!(!w.would_fit(160 * MIB, 7, |id| id == 9 || id == 1) && w.would_fit(56 * MIB, 7, nine));
    }
    #[test]
    fn waiting_is_for_a_place_of_ones_own_that_would_do() {
        let mut w = Window::new(16 * MIB);
        for (id, (size, payer)) in [(4, 1), (4, 2), (4, 1), (3, 1)].into_iter().enumerate() {
            assert!(w.alloc(size * MIB, payer, id as u32).is_some());
        }
        let would = |size: u64, coming: &[u32]| w.worth_waiting(size, 1, |id| coming.contains(&id));
        assert!(!would(MIB, &[]), "nothing is coming");
        assert_eq!([would(4 * MIB, &[0]), would(4 * MIB + 1, &[0])], [true, false], "the first place, up to the other's");
        assert_eq!([would(8 * MIB, &[2, 3]), would(8 * MIB + 1, &[0, 2, 3])], [true, false], "two that touch and the end");
        assert!(!would(2 * MIB, &[1]) && w.worth_waiting(2 * MIB, 2, |id| id == 1), "a place is waited for by its own program alone");
        assert!(!would(u64::MAX, &[0, 2, 3]) && !would(0, &[0]));
    }
}

//! The free space of one part of the device's host-visible window (`window`), as byte offsets. Host
//! objects come in every size up to `limits::CTX_HOSTMEM_MAX`, so a freed extent
//! joins its neighbours: a window that holds nothing is one extent again,
//! whatever it held before.
use alloc::vec::Vec;
const PAGE: u64 = 4096;
pub struct Extents {
    /// (offset, size), page-granular, by offset; no two overlap or touch.
    free: Vec<(u64, u64)>,
    live: usize,
    len: u64,
}
pub(crate) fn pages(size: u64) -> Option<u64> { Some(size.checked_add(PAGE - 1)? & !(PAGE - 1)) }
impl Extents {
    pub fn new(len: u64) -> Self {
        let len = len & !(PAGE - 1);
        Self { free: if len == 0 { Vec::new() } else { alloc::vec![(0, len)] }, live: 0, len }
    }
    pub fn len(&self) -> u64 { self.len }
    /// The lowest extent that fits `size`, rounded up to pages; None when none does.
    pub fn alloc(&mut self, size: u64) -> Option<u64> {
        let size = pages(size).filter(|&s| s != 0)?;
        // n live extents leave at most n + 1 free ones: room for them now, so no
        // free ever needs memory.
        self.free.try_reserve((self.live + 2).saturating_sub(self.free.len())).ok()?;
        let i = self.free.iter().position(|&(_, s)| s >= size)?;
        let (offset, whole) = self.free[i];
        if whole == size { self.free.remove(i); } else { self.free[i] = (offset + size, whole - size); }
        self.live += 1;
        Some(offset)
    }
    /// Give back what `alloc(size)` answered. False, with nothing changed, for an
    /// extent that is free already, in whole or in part, or outside the window: it
    /// would be handed out twice, or name nothing.
    pub fn free(&mut self, offset: u64, size: u64) -> bool {
        let Some(size) = pages(size).filter(|&s| s != 0) else { return false };
        let Some(end) = offset.checked_add(size).filter(|&e| e <= self.len) else { return false };
        let i = self.free.partition_point(|&(o, _)| o < offset);
        let before = if i > 0 { Some(self.free[i - 1]) } else { None };
        let after = self.free.get(i).copied();
        if self.live == 0 || before.is_some_and(|(o, s)| o + s > offset) || after.is_some_and(|(o, _)| o < end) {
            return false;
        }
        self.live -= 1;
        let joins_before = before.is_some_and(|(o, s)| o + s == offset);
        match after.filter(|&(o, _)| o == end) {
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
            let all: Vec<u64> = (0..190).map(|_| w.alloc(size).unwrap()).collect();
            // Freed in three interleaved runs, so each kind of join happens.
            for run in 0..3 { for &o in all.iter().skip(run).step_by(3) { assert!(w.free(o, size)); } }
            assert_eq!(w.free, [(0, 256 * MIB)]);
        }
        assert_eq!(w.alloc(256 * MIB), Some(0));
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
                if let Some(o) = w.alloc(size) {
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
        }
    }
    #[test]
    fn what_is_free_is_not_freed_again() {
        let mut w = Extents::new(16 * PAGE);
        let (a, b) = (w.alloc(4 * PAGE).unwrap(), w.alloc(4 * PAGE).unwrap());
        assert!(w.free(a, 4 * PAGE));
        let was = w.free.clone();
        assert!(!w.free(a, 4 * PAGE) && !w.free(a, PAGE) && !w.free(b, 5 * PAGE) && !w.free(16 * PAGE, PAGE));
        assert!(!w.free(u64::MAX - PAGE, 2 * PAGE) && !w.free(b, 0));
        assert_eq!(w.free, was);
        assert!(w.free(b, 4 * PAGE));
        assert_eq!((w.alloc(0), w.alloc(u64::MAX), w.alloc(17 * PAGE)), (None, None, None));
    }
}

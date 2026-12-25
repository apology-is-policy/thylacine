//! How many wrong recovery phrases a name may be tried with: five within any minute
//! (CORVUS-DESIGN.md C-16). Each costs corvus a key derivation, and whoever tries has shown
//! nothing yet. It is kept in memory: a restart forgets it.
use crate::MAX_USER_LEN;

pub const WRONG_MAX: usize = 5;
pub const WINDOW_MS: u64 = 60_000;

#[derive(Clone, Copy)]
struct Name {
    len: usize,
    name: [u8; MAX_USER_LEN],
    /// When the last ones were, the oldest first.
    at: [u64; WRONG_MAX],
    n: usize,
}

const NOBODY: Name = Name { len: 0, name: [0; MAX_USER_LEN], at: [0; WRONG_MAX], n: 0 };

impl Name {
    fn is(&self, name: &[u8]) -> bool {
        self.n > 0 && self.name[..self.len] == *name
    }

    fn forget_before(&mut self, now: u64) {
        let old = self.at[..self.n].iter().take_while(|&&t| now.saturating_sub(t) >= WINDOW_MS).count();
        self.at.copy_within(old..self.n, 0);
        self.n -= old;
    }
}

/// `N` names at once. A name has its place from its first wrong phrase until a minute after its
/// last, so with one place for each name there is, none is ever refused one.
pub struct Limit<const N: usize>([Name; N]);

impl<const N: usize> Limit<N> {
    pub const fn new() -> Self {
        Self([NOBODY; N])
    }

    /// Whether `name` may be tried now, `now` in milliseconds of a clock that only goes on.
    pub fn allows(&mut self, name: &[u8], now: u64) -> bool {
        self.0.iter_mut().for_each(|e| e.forget_before(now));
        match self.0.iter().find(|e| e.is(name)) {
            Some(e) => e.n < WRONG_MAX,
            None => name.len() <= MAX_USER_LEN && self.0.iter().any(|e| e.n == 0),
        }
    }

    /// `name` was tried with a wrong one, which `allows` had let through.
    pub fn wrong(&mut self, name: &[u8], now: u64) {
        let i = self.0.iter().position(|e| e.is(name)).or_else(|| self.0.iter().position(|e| e.n == 0));
        let Some(e) = i.map(|i| &mut self.0[i]).filter(|_| name.len() <= MAX_USER_LEN) else { return };
        if e.n == 0 {
            e.len = name.len();
            e.name[..name.len()].copy_from_slice(name);
        }
        if e.n == WRONG_MAX {
            e.at.copy_within(1.., 0);
            e.n -= 1;
        }
        e.at[e.n] = now;
        e.n += 1;
    }

    /// `name` was opened: what was wrong before is forgotten.
    pub fn right(&mut self, name: &[u8]) {
        if let Some(e) = self.0.iter_mut().find(|e| e.is(name)) {
            e.n = 0;
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    /// Tries `name` at each of `at`, always wrongly; which of them were let through.
    fn tried<const N: usize>(l: &mut Limit<N>, name: &[u8], at: &[u64]) -> std::vec::Vec<bool> {
        at.iter()
            .map(|&t| {
                let ok = l.allows(name, t);
                if ok {
                    l.wrong(name, t);
                }
                ok
            })
            .collect()
    }

    #[test]
    fn five_wrong_ones_in_any_minute_and_no_sixth() {
        let mut l = Limit::<4>::new();
        assert_eq!(tried(&mut l, b"cora", &[0, 0, 0, 0, 0, 0, 1, 59_999]), [true, true, true, true, true, false, false, false]);
        let mut l = Limit::<4>::new();
        assert_eq!(tried(&mut l, b"cora", &[0, 10_000, 20_000, 30_000, 59_999, 59_999]), [true, true, true, true, true, false]);
        // Each place comes back a minute after the try that took it, not all of them at once.
        assert_eq!(tried(&mut l, b"cora", &[60_000, 60_000, 69_999, 70_000, 70_000]), [true, false, false, true, false]);
    }

    #[test]
    fn a_name_that_was_closed_opens_by_itself() {
        let mut l = Limit::<4>::new();
        tried(&mut l, b"cora", &[7, 8, 9, 10, 11]);
        // Asking does not keep it closed.
        for t in (11..60_007).step_by(997) {
            assert!(!l.allows(b"cora", t), "{t}");
        }
        assert!(l.allows(b"cora", 60_007));
        assert_eq!(tried(&mut l, b"cora", &[200_000; 6]), [true, true, true, true, true, false]);
    }

    #[test]
    fn names_do_not_count_for_each_other() {
        let mut l = Limit::<4>::new();
        tried(&mut l, b"cora", &[0; 5]);
        assert!(!l.allows(b"cora", 1));
        for other in [&b"cor"[..], b"corax", b"", b"dan"] {
            assert_eq!(tried(&mut l, other, &[1]), [true]);
            l.right(other);
        }
        assert!(!l.allows(b"cora", 1));
    }

    #[test]
    fn a_right_one_forgets_the_wrong_ones_of_its_name_only() {
        let mut l = Limit::<4>::new();
        tried(&mut l, b"cora", &[0; 4]);
        tried(&mut l, b"dan", &[0; 5]);
        l.right(b"cora");
        l.right(b"nobody");
        assert_eq!(tried(&mut l, b"cora", &[1; 6]), [true, true, true, true, true, false]);
        assert!(!l.allows(b"dan", 1));
    }

    /// With a place for every name there is, nobody is let through uncounted, whoever came before.
    #[test]
    fn a_place_is_free_again_a_minute_after_its_last_wrong_one() {
        let mut l = Limit::<2>::new();
        tried(&mut l, b"a", &[0, 30_000]);
        tried(&mut l, b"b", &[1]);
        assert!(!l.allows(b"c", 2));
        assert_eq!(tried(&mut l, b"c", &[60_000, 60_001]), [false, true]);
        assert_eq!(tried(&mut l, b"a", &[60_002; 5]), [true, true, true, true, false]);
        let long = [b'x'; MAX_USER_LEN + 1];
        assert!(!l.allows(&long, 500_000));
        l.wrong(&long, 500_000);
        assert!(l.allows(&long[1..], 500_000));
    }
}

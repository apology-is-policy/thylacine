//! Progress checks for a driver whose hardware protocol requires deadlines.
//! One history for a single execution thread. A successful timeout must
//! advance time, whereas two MMIO polls may fall in the same clock tick.

/// Leave room for deadline arithmetic (the longest board wait is under a
/// minute). A saturated clock cannot measure another interval.
const LIMIT: u64 = u64::MAX - 3_600_000_000_000;
/// An iteration backstop, not a time estimate. Even at one sample per
/// nanosecond this spans a full 1 ms tick. A stopped clock must never
/// leave the device thread spinning until a deadline it cannot reach.
const MAX_REPEATS: u32 = 1 << 20;

#[derive(Clone, Copy, Default)]
pub(crate) struct Progress {
    last: u64,
    repeats: u32,
}

impl Progress {
    /// Require actual progress before mapping a device. A fixed positive
    /// value is just as useless for a timeout as a zero reading.
    pub(crate) fn start(mut read: impl FnMut() -> u64) -> Option<Self> {
        let mut p = Self::default();
        let first = read();
        if !p.accept(first, false) {
            return None;
        }
        loop {
            let now = read();
            if !p.accept(now, false) {
                return None;
            }
            if now > first {
                return Some(p);
            }
            core::hint::spin_loop();
        }
    }

    // The caller must abandon the device on false. Never return the old
    // value as a substitute for a failed or regressing sample.
    pub(crate) fn accept(&mut self, now: u64, waited: bool) -> bool {
        if now == 0 || now > LIMIT || now < self.last {
            return false;
        }
        if now == self.last {
            if waited || self.repeats == MAX_REPEATS {
                return false;
            }
            self.repeats += 1;
        } else {
            self.last = now;
            self.repeats = 0;
        }
        true
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn require_a_tick_before_the_first_grant_is_used() {
        for samples in [&[0][..], &[5, 0], &[3, 3, 2], &[u64::MAX]] {
            let mut it = samples.iter().copied();
            assert!(Progress::start(|| it.next().unwrap()).is_none());
        }
        let mut remaining = MAX_REPEATS + 2;
        assert!(Progress::start(|| {
            remaining -= 1;
            1
        })
        .is_none());
        assert_eq!(remaining, 0);
        let mut ticks = [1, 1, 2].into_iter();
        let mut p = Progress::start(|| ticks.next().unwrap()).unwrap();
        assert!(!p.accept(1, false));
    }

    #[test]
    fn unavailable_at_start_or_lost_in_service() {
        for bad in [0, LIMIT + 1, u64::MAX] {
            assert!(!Progress::default().accept(bad, false));
            let mut p = Progress::default();
            assert!(p.accept(123, false));
            assert!(!p.accept(bad, false));
        }
    }

    #[test]
    fn rollback_even_after_a_wait() {
        for waited in [false, true] {
            let mut p = Progress::default();
            assert!(p.accept(200, false));
            assert!(!p.accept(199, waited));
        }
    }

    #[test]
    fn only_a_timeout_requires_immediate_progress() {
        let mut p = Progress::default();
        assert!(p.accept(20, false));
        assert!(p.accept(20, false));
        assert!(p.accept(21, true));
        assert!(!p.accept(21, true));
    }

    #[test]
    fn a_tick_renews_a_finite_spin_budget() {
        let mut p = Progress::default();
        assert!(p.accept(1, false));
        for _ in 0..MAX_REPEATS {
            assert!(p.accept(1, false));
        }
        assert!(p.accept(2, false));
        for _ in 0..MAX_REPEATS {
            assert!(p.accept(2, false));
        }
        assert!(!p.accept(2, false));
    }
}

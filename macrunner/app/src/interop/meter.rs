// How much the guest may have the app hold: open files, and bytes kept for its fids. A session has
// a bound of its own and the line has one over all of them, so that no program of the guest takes what
// another session or the app itself needs.
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::Arc;

pub struct Meter {
    used: AtomicUsize,
    max: usize,
    over: Option<Arc<Meter>>,
}

impl Meter {
    pub fn new(max: usize, over: Option<Arc<Meter>>) -> Arc<Meter> {
        Arc::new(Meter {
            used: AtomicUsize::new(0),
            max,
            over,
        })
    }

    pub fn max(&self) -> usize {
        self.max
    }

    fn add(&self, n: usize) -> bool {
        let more = |used: usize| used.checked_add(n).filter(|&u| u <= self.max);
        if self
            .used
            .fetch_update(Ordering::Relaxed, Ordering::Relaxed, more)
            .is_err()
        {
            return false;
        }
        if self.over.as_ref().is_none_or(|o| o.add(n)) {
            return true;
        }
        self.used.fetch_sub(n, Ordering::Relaxed);
        false
    }

    fn sub(&self, n: usize) {
        self.used.fetch_sub(n, Ordering::Relaxed);
        if let Some(o) = &self.over {
            o.sub(n);
        }
    }

    pub fn take(self: &Arc<Meter>, n: usize) -> Option<Taken> {
        self.add(n).then(|| Taken {
            of: self.clone(),
            n,
        })
    }
}

/// A bound with a part that is always there, and one that may be another's at the moment.
pub struct Queue {
    own: Arc<Meter>,
    more: Arc<Meter>,
}

impl Queue {
    pub fn new(own: usize, more: Arc<Meter>) -> Queue {
        Queue {
            own: Meter::new(own, None),
            more,
        }
    }

    pub fn take(&self, n: usize) -> Option<Taken> {
        self.own.take(n).or_else(|| self.more.take(n))
    }
}

/// What was taken, until it is dropped.
pub struct Taken {
    of: Arc<Meter>,
    n: usize,
}

impl Taken {
    pub fn more(&mut self, n: usize) -> bool {
        let ok = self.of.add(n);
        if ok {
            self.n += n;
        }
        ok
    }
}

impl Taken {
    pub fn n(&self) -> usize {
        self.n
    }

    /// `n` of these are `to`'s from now on, which was taken from the same meter.
    pub fn give(&mut self, to: &mut Taken, n: usize) {
        debug_assert!(Arc::ptr_eq(&self.of, &to.of));
        self.n -= n;
        to.n += n;
    }
}

impl Drop for Taken {
    fn drop(&mut self) {
        self.of.sub(self.n);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_session_is_held_to_its_bound_and_all_of_them_to_the_lines() {
        let line = Meter::new(10, None);
        let (a, b) = (
            Meter::new(6, Some(line.clone())),
            Meter::new(6, Some(line.clone())),
        );
        let mut one = a.take(4).unwrap();
        assert!(a.take(3).is_none(), "past its own");
        assert!(one.more(2) && !one.more(1));
        let two = b.take(4).unwrap();
        assert!(b.take(1).is_none(), "past the line's");
        // What was refused by the line is not held against the session.
        assert_eq!(b.used.load(Ordering::Relaxed), 4);
        drop(one);
        let three = b.take(2).unwrap();
        drop((two, three));
        for m in [&line, &a, &b] {
            assert_eq!(m.used.load(Ordering::Relaxed), 0);
        }
        assert!(a.take(usize::MAX).is_none());
    }
}

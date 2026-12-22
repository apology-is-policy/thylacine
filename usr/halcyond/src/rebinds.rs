//! Which terminals still have to bind afresh to a compositor that came back
//! (COMPOSITOR-SUPERVISION section 10, vote M101). Each host opens a
//! connection of its own to the compositor to bind, and the compositor refuses
//! one past its few, so they are asked one at a time: the next once the last
//! has announced its binding, or after `ANSWER_NS`. One that has not answered
//! is asked again after the rest, `ASKS` times in all.

use alloc::collections::VecDeque;

/// How long the next terminal waits for the last one's announcement.
pub const ANSWER_NS: u64 = 1_000_000_000;
/// How many times a terminal is asked.
pub const ASKS: u8 = 3;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Step {
    /// Ask this pane's terminal now.
    Ask(u32),
    /// This pane's terminal answered none of its asks.
    GaveUp(u32),
}

#[derive(Debug, Default)]
pub struct Rebinds {
    /// Panes to ask, in order, each with the asks it has had.
    queue: VecDeque<(u32, u8)>,
    /// The pane asked, its asks, and when its answer is overdue.
    asked: Option<(u32, u8, u64)>,
}

impl Rebinds {
    pub const fn new() -> Self {
        Rebinds { queue: VecDeque::new(), asked: None }
    }

    /// Ask this pane's terminal, after those already waiting.
    pub fn add(&mut self, leaf: u32) {
        self.settled(leaf);
        self.queue.push_back((leaf, 0));
    }

    /// The compositor they were to bind to is gone.
    pub fn clear(&mut self) {
        self.queue.clear();
        self.asked = None;
    }

    /// This pane's terminal announced its binding, however late, or is gone.
    pub fn settled(&mut self, leaf: u32) {
        self.queue.retain(|&(l, _)| l != leaf);
        if self.asked.is_some_and(|(l, _, _)| l == leaf) {
            self.asked = None;
        }
    }

    /// What to do at `now_ns`; called until it answers None.
    pub fn step(&mut self, now_ns: u64) -> Option<Step> {
        if let Some((leaf, asks, due)) = self.asked {
            if now_ns < due {
                return None;
            }
            self.asked = None;
            if asks >= ASKS {
                return Some(Step::GaveUp(leaf));
            }
            self.queue.push_back((leaf, asks));
        }
        let (leaf, asks) = self.queue.pop_front()?;
        self.asked = Some((leaf, asks + 1, now_ns.saturating_add(ANSWER_NS)));
        Some(Step::Ask(leaf))
    }

    /// When `step` next has something to say, for the caller's wait.
    pub fn deadline(&self) -> Option<u64> {
        match self.asked {
            Some((_, _, due)) => Some(due),
            None if self.queue.is_empty() => None,
            None => Some(0),
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const S: u64 = ANSWER_NS;

    fn of(leaves: &[u32]) -> Rebinds {
        let mut r = Rebinds::new();
        for &l in leaves {
            r.add(l);
        }
        r
    }

    #[test]
    fn one_terminal_is_asked_at_a_time_and_an_answer_brings_the_next() {
        let mut r = of(&[4, 7, 9]);
        assert_eq!(r.deadline(), Some(0));
        assert_eq!(r.step(10), Some(Step::Ask(4)));
        assert_eq!(r.step(10), None, "the next waits for the answer");
        assert_eq!(r.deadline(), Some(10 + S));
        r.settled(4);
        assert_eq!(r.step(11), Some(Step::Ask(7)));
        assert_eq!(r.step(11 + S - 1), None);
        assert_eq!(r.step(11 + S), Some(Step::Ask(9)), "or for its time to pass");
        r.settled(9);
        assert_eq!(r.step(11 + S), Some(Step::Ask(7)), "the silent one again, last");
        r.settled(7);
        assert_eq!(r.step(12 + 9 * S), None);
        assert_eq!(r.deadline(), None);
    }

    #[test]
    fn a_silent_terminal_is_asked_three_times_and_then_said() {
        let mut r = of(&[4]);
        let mut said = alloc::vec::Vec::new();
        for i in 0..8 {
            while let Some(s) = r.step(i * S) {
                said.push(s);
            }
        }
        assert_eq!(said, [Step::Ask(4), Step::Ask(4), Step::Ask(4), Step::GaveUp(4)]);
        assert_eq!(r.deadline(), None);
    }

    #[test]
    fn a_late_answer_counts_and_a_terminal_gone_is_not_asked() {
        let mut r = of(&[4, 7, 9]);
        assert_eq!(r.step(0), Some(Step::Ask(4)));
        assert_eq!(r.step(S), Some(Step::Ask(7)));
        r.settled(4);
        r.settled(9);
        r.settled(7);
        assert_eq!(r.step(5 * S), None);
        // A new compositor starts over.
        let mut r = of(&[4, 7]);
        assert_eq!(r.step(0), Some(Step::Ask(4)));
        r.clear();
        assert_eq!((r.step(5 * S), r.deadline()), (None, None));
        // One asked for twice is asked once.
        let mut r = of(&[4, 4]);
        assert_eq!(r.step(0), Some(Step::Ask(4)));
        r.settled(4);
        assert_eq!(r.step(5 * S), None);
    }
}

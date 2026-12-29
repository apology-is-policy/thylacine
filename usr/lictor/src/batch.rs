//! What one input device has for the compositor since it last asked.
//!
//! The compositor folds held keys itself, but Caps Lock it cannot: the key may have been
//! pressed at a trusted screen, or its event lost with others. So a batch says the lock's
//! state ahead of its first key and again where it changes, and nobody has to have seen
//! an earlier one.
use crate::keymap::{EV_LED, LED_CAPSL};
use alloc::vec::Vec;

/// Type, code and value, as evdev has them.
pub type Event = (u16, u16, u32);
/// SYN_DROPPED: events were lost here, and whoever tracks what is down starts over.
pub const LOST: Event = (0, 3, 0);
const MOST: usize = 256;

#[derive(Default)]
pub struct Batch {
    events: Vec<Event>,
    /// The state of the lock that this batch says last.
    told: Option<bool>,
}

impl Batch {
    /// `caps`: the lock, with a key of a keyboard's; None with any other event. Losing a
    /// release could stick a key, so a batch that is full becomes the word of a loss.
    /// A keyboard may send its lamps back as events, and those are no word of the lock's.
    pub fn give(&mut self, event: Event, caps: Option<bool>) {
        if event.0 == EV_LED {
            return;
        }
        let lock = caps.filter(|_| caps != self.told);
        if self.events.len() + usize::from(lock.is_some()) >= MOST {
            return self.lose();
        }
        if let Some(on) = lock {
            self.events.push((EV_LED, LED_CAPSL, on.into()));
            self.told = lock;
        }
        self.events.push(event);
    }
    pub fn clear(&mut self) {
        self.events.clear();
        self.told = None;
    }
    pub fn lose(&mut self) {
        self.clear();
        self.events.push(LOST);
    }
    /// Keep the word of a loss and nothing else. How many events a hand made are gone.
    pub fn withhold(&mut self) -> usize {
        let made = self.events.iter().filter(|event| **event != LOST && event.0 != EV_LED).count();
        self.events.retain(|event| *event == LOST);
        self.told = None;
        made
    }
    pub fn take(&mut self) -> Vec<Event> {
        self.told = None;
        core::mem::take(&mut self.events)
    }
    pub fn is_empty(&self) -> bool {
        self.events.is_empty()
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const ON: Event = (EV_LED, LED_CAPSL, 1);
    const OFF: Event = (EV_LED, LED_CAPSL, 0);
    fn key(code: u16) -> Event {
        (1, code, 1)
    }

    #[test]
    fn a_batch_says_the_lock_before_its_first_key_and_where_it_changes() {
        let mut b = Batch::default();
        for (code, caps) in [(30, false), (31, false), (58, true), (30, true), (58, false)] {
            b.give(key(code), Some(caps));
            b.give((0, 0, 0), None);
        }
        let syn = (0, 0, 0);
        assert_eq!(b.take(), [OFF, key(30), syn, key(31), syn, ON, key(58), syn, key(30), syn, OFF, key(58), syn]);
        assert!(b.is_empty());
        // The next one says it again, for whoever takes it may have seen none before.
        b.give(syn, None);
        b.give(key(30), Some(false));
        assert_eq!(b.take(), [syn, OFF, key(30)]);
    }

    #[test]
    fn a_lamp_that_a_keyboard_sends_back_is_not_the_locks_word() {
        let mut b = Batch::default();
        for caps in [true, false] {
            b.give(key(58), Some(caps));
        }
        b.give(ON, None);
        b.give(OFF, Some(true));
        b.give(key(30), Some(false));
        assert_eq!(b.take(), [ON, key(58), OFF, key(58), key(30)]);
        // It fills no batch either.
        for _ in 0..2 * MOST {
            b.give(ON, None);
        }
        assert!(b.is_empty());
    }

    #[test]
    fn after_every_loss_the_lock_is_said_again() {
        let losses: [fn(&mut Batch); 3] = [Batch::clear, Batch::lose, |b| assert_eq!(b.withhold(), 1)];
        for (lose, left) in losses.iter().zip([&[][..], &[LOST], &[]]) {
            let mut b = Batch::default();
            b.give(key(30), Some(true));
            lose(&mut b);
            b.give(key(31), Some(true));
            assert_eq!(b.take(), [left, &[ON, key(31)]].concat());
        }
        let mut b = Batch::default();
        b.lose();
        b.give(key(30), Some(false));
        b.give((2, 0, 5), None);
        assert_eq!(b.withhold(), 2, "the lock is nothing that a hand made");
        assert_eq!(b.take(), [LOST]);
    }

    #[test]
    fn a_full_batch_becomes_the_word_of_a_loss() {
        for caps in [None, Some(true)] {
            let mut b = Batch::default();
            let room = MOST - usize::from(caps.is_some());
            for _ in 0..room {
                b.give(key(30), caps);
            }
            assert_eq!(b.events.len(), MOST);
            b.give(key(30), caps);
            assert_eq!(b.events, [LOST]);
        }
        // One place is left, and the key needs two: it is not handed on without the lock.
        let mut b = Batch::default();
        for _ in 0..MOST - 1 {
            b.give((0, 0, 0), None);
        }
        b.give(key(30), Some(true));
        assert_eq!(b.take(), [LOST]);
    }
}

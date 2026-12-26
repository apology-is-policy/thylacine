//! What is typed at a hosted program and its terminal has not taken yet.
//!
//! A pts master takes what fits and answers 0 when its reader does not read. What it refused
//! stays here, later keys go behind it, and every offer is the whole of it. So nothing typed is
//! lost while somebody reads, a ^C gets through behind a line that does not fit, and ptyfs knows
//! an offer made again by its beginning: a ^D that a line mode refused goes with that line mode
//! (PTY-DESIGN 5). A host that gave up and dropped it could not be told from one that offers it.

use alloc::vec::Vec;

/// What is held for a program that does not read; the newest goes first, as on the console.
pub const HELD_MAX: usize = 4096;
/// So many refusals in a row, a millisecond apart, are a reader at work. After them the reader
/// is taken for one that does not read, and offers are made at leisure.
const BRISK: u32 = 200;
const BRISK_MS: u32 = 1;
const SLOW_MS: u32 = 50;

/// What the host may do until the next offer.
#[derive(Debug, PartialEq, Eq, Clone, Copy)]
pub enum Wait {
    /// Nothing is held: sleep until something is typed.
    Idle,
    /// Wait for what is typed next, so long at most, and offer again.
    Listen(u32),
    /// Take nothing more, wait so long, and offer again: a paste waits where it comes from.
    Rest(u32),
}

/// What became of an offer.
#[derive(Debug, PartialEq, Eq, Clone, Copy)]
pub enum Offer {
    Taken,
    Held,
    /// Held, but for so many bytes past `HELD_MAX`, which are gone. Said once, until the
    /// reader reads again.
    Cut(usize),
    /// The terminal is gone, and what was held with it.
    Failed,
}

#[derive(Default)]
pub struct Typed {
    held: Vec<u8>,
    /// How much of `held` is taken; it goes when it is half of it, so a long paste is not
    /// moved up for every piece.
    taken: usize,
    refusals: u32,
    said: bool,
}

impl Typed {
    pub const fn new() -> Typed {
        Typed { held: Vec::new(), taken: 0, refusals: 0, said: false }
    }

    fn len(&self) -> usize {
        self.held.len() - self.taken
    }

    pub fn is_empty(&self) -> bool {
        self.len() == 0
    }

    fn forget(&mut self) {
        self.held = Vec::new();
        self.taken = 0;
        self.refusals = 0;
    }

    /// The reader has refused for as long as a reader at work would not.
    pub fn is_stuck(&self) -> bool {
        self.refusals >= BRISK
    }

    pub fn push(&mut self, bytes: &[u8]) {
        self.held.extend_from_slice(bytes);
    }

    /// Offers all of it, until it is taken or refused. `write` answers as a write does.
    pub fn offer(&mut self, write: &mut dyn FnMut(&[u8]) -> i64) -> Offer {
        while !self.is_empty() {
            let took = write(&self.held[self.taken..]);
            if took < 0 {
                self.forget();
                return Offer::Failed;
            }
            if took == 0 {
                self.refusals = self.refusals.saturating_add(1);
                let past = self.len().saturating_sub(HELD_MAX);
                if !self.is_stuck() || past == 0 {
                    return Offer::Held;
                }
                self.held.truncate(self.taken + HELD_MAX);
                return if core::mem::replace(&mut self.said, true) { Offer::Held } else { Offer::Cut(past) };
            }
            self.taken += (took as usize).min(self.len());
            if self.taken * 2 >= self.held.len() {
                self.held.drain(..self.taken);
                self.taken = 0;
            }
            self.refusals = 0;
            self.said = false;
        }
        self.forget();
        Offer::Taken
    }

    pub fn wait(&self) -> Wait {
        if self.is_empty() {
            Wait::Idle
        } else if self.is_stuck() {
            Wait::Listen(SLOW_MS)
        } else if self.len() < HELD_MAX {
            Wait::Listen(BRISK_MS)
        } else {
            Wait::Rest(BRISK_MS)
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use alloc::vec;

    /// A terminal with room for `room` bytes, that says what it was offered.
    struct Tty {
        room: usize,
        got: Vec<u8>,
        offers: Vec<Vec<u8>>,
    }

    impl Tty {
        fn new(room: usize) -> Tty {
            Tty { room, got: Vec::new(), offers: Vec::new() }
        }
        fn write(&mut self, b: &[u8]) -> i64 {
            self.offers.push(b.to_vec());
            let n = b.len().min(self.room);
            self.got.extend_from_slice(&b[..n]);
            self.room -= n;
            n as i64
        }
    }

    #[test]
    fn what_was_refused_comes_first_in_every_later_offer() {
        let (mut t, mut tty) = (Typed::new(), Tty::new(2));
        t.push(b"ab\x04");
        assert_eq!(t.offer(&mut |b| tty.write(b)), Offer::Held);
        t.push(b"c");
        t.push(b"\x04");
        assert_eq!(t.offer(&mut |b| tty.write(b)), Offer::Held);
        assert_eq!(tty.offers.last().unwrap(), b"\x04c\x04", "one write, the refused byte first");
        tty.room = 9;
        assert_eq!(t.offer(&mut |b| tty.write(b)), Offer::Taken);
        assert_eq!(tty.got, b"ab\x04c\x04");
        assert!(t.is_empty() && t.wait() == Wait::Idle);
    }

    #[test]
    fn a_reader_at_work_loses_nothing_of_a_paste() {
        let (mut t, mut tty) = (Typed::new(), Tty::new(0));
        let paste: Vec<u8> = (0..5 * HELD_MAX).map(|i| i as u8).collect();
        t.push(&paste);
        let mut refused = 0;
        while !t.is_empty() {
            let is = t.offer(&mut |b| tty.write(b));
            assert!(is == Offer::Held || is == Offer::Taken, "nothing is cut");
            if t.len() >= HELD_MAX {
                assert_eq!(t.wait(), Wait::Rest(BRISK_MS), "and no more is taken meanwhile");
            }
            refused += 1;
            if refused % (BRISK as usize - 1) == 0 {
                tty.room = 1000;
            }
        }
        assert_eq!(tty.got, paste);
    }

    #[test]
    fn a_reader_that_does_not_read_costs_the_newest_past_the_bound() {
        let mut t = Typed::new();
        t.push(&vec![b'a'; HELD_MAX]);
        t.push(b"new");
        for _ in 1..BRISK {
            assert_eq!(t.offer(&mut |_| 0), Offer::Held);
        }
        assert_eq!(t.offer(&mut |_| 0), Offer::Cut(3));
        assert_eq!(t.wait(), Wait::Listen(SLOW_MS), "what is typed is still heard");
        t.push(b"\x03");
        let mut seen = 0;
        assert_eq!(t.offer(&mut |b| { seen = b.len(); 0 }), Offer::Held, "said once");
        assert_eq!(t.len(), HELD_MAX);
        assert_eq!(seen, HELD_MAX + 1, "a signal character behind a full hold is offered once");
        assert_eq!(t.offer(&mut |b| b.len() as i64), Offer::Taken);
        assert!(!t.is_stuck());
    }

    #[test]
    fn a_terminal_that_is_gone_takes_what_was_held_with_it() {
        let mut t = Typed::new();
        t.push(b"abc");
        assert_eq!(t.offer(&mut |_| -1), Offer::Failed);
        assert!(t.is_empty() && t.wait() == Wait::Idle);
    }
}

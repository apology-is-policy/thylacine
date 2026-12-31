// One question at a time to the firmware of a Raspberry Pi, over the property channel of its mailbox.
//
// The question lies in a page that both sides reach, the answer is written over it, and the mailbox carries nothing
// but the page's address. There is no way to take a question back: a page whose answer has not come belongs to the
// firmware for good. So after a question without a good answer nothing is asked any more (`Error::Lost`).

#![no_std]

#[cfg(test)]
extern crate std;
#[cfg(test)]
mod tests;

/// The first mailbox, from the firmware, and the second, to it. Offsets from the start of the pair.
const FROM: u32 = 0x00;
const FROM_STATUS: u32 = 0x18;
const TO: u32 = 0x20;
const TO_STATUS: u32 = 0x38;
const FULL: u32 = 1 << 31;
const EMPTY: u32 = 1 << 30;
/// The channel for questions about the board, in the four bits that an address leaves free.
const PROPERTY: u32 = 8;
const DONE: u32 = 0x8000_0000;

const US: u64 = 1_000;
const MS: u64 = 1_000_000;
/// At least so long an answer is waited for: the firmware does one thing at a time, and may be busy with the display. There is one more
/// look at the end: what is there then is the answer, however long this program was not running. To refuse it would lose the page for
/// nothing. The same goes for the room.
const ANSWER: u64 = 3_000 * MS;
const ROOM: u64 = 100 * MS;
/// So a question takes no longer than this, for whoever has a time of its own to keep.
pub const LONGEST: u64 = ROOM + ANSWER;
/// More than a mailbox of the chip holds.
const LEFT_OVER: u32 = 64;

/// The registers of the mailbox, the page, and a clock.
pub trait Mail {
    fn get(&mut self, at: u32) -> u32;
    fn set(&mut self, at: u32, value: u32);
    /// A word of the page.
    fn load(&mut self, word: usize) -> u32;
    fn store(&mut self, word: usize, value: u32);
    /// What was stored is there for the firmware before the next register is written.
    fn handed_over(&mut self);
    /// What is loaded from here on is not older than the last register that was read.
    fn taken_back(&mut self);
    /// Nanoseconds, from any start. Never goes back.
    fn now(&mut self) -> u64;
    /// Lets at least so many nanoseconds go by.
    fn pause(&mut self, ns: u64);
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Error {
    /// The question is no whole one, or longer than the page.
    Argument,
    /// The registers say what no mailbox can.
    NoMailbox,
    /// Mail that nobody here asked for does not end.
    Flood,
    /// The mailbox takes nothing.
    NoRoom,
    /// No answer in time.
    Silent,
    /// The firmware answers with this code for the question as a whole. 0x80000001 is what it says for one tag that it does not serve.
    Refused(u32),
    /// The answer is of another length than the question.
    Length(u32),
    /// An earlier question had no good answer, and the page may be the firmware's still.
    Lost,
}

pub struct Channel<M> {
    m: M,
    /// Where the page lies for the firmware.
    page: u32,
    words: usize,
    lost: bool,
    took: u64,
}

impl<M: Mail> Channel<M> {
    /// `page` is the address that the firmware uses, which is not the CPU's. `words` is how long the page is.
    pub fn new(m: M, page: u32, words: usize) -> Result<Channel<M>, Error> {
        if page & 0xf != 0 { Err(Error::Argument) } else { Ok(Channel { m, page, words, lost: false, took: 0 }) }
    }

    /// How many nanoseconds the last answer that came was waited for, whatever it said.
    pub fn took(&self) -> u64 {
        self.took
    }

    /// `text` is a whole question, with its length in bytes at the front, and has the answer afterwards: the page as it came back,
    /// for `Refused` and `Length` too. Nothing in it is to be used then, and it says what the firmware had to say. With any other
    /// error it is as it was.
    pub fn ask(&mut self, text: &mut [u32]) -> Result<(), Error> {
        if self.lost {
            return Err(Error::Lost);
        }
        if text.len() < 3 || text.len() > self.words || text[0] as usize != 4 * text.len() || text[1] != 0 || text[text.len() - 1] != 0 {
            return Err(Error::Argument);
        }
        // What lies there from before us is no answer to us.
        let mut left_over = 0;
        while !self.nothing(FROM_STATUS, EMPTY)? {
            if left_over == LEFT_OVER {
                return Err(Error::Flood);
            }
            self.m.get(FROM);
            left_over += 1;
        }
        let end = self.m.now() + ROOM;
        while self.nothing(TO_STATUS, FULL)? {
            if self.m.now() >= end {
                return Err(Error::NoRoom);
            }
            self.m.pause(10 * US);
        }
        for (at, word) in text.iter().enumerate() {
            self.m.store(at, *word);
        }
        self.m.handed_over();
        self.lost = true; // until it is answered
        self.m.set(TO, self.page | PROPERTY);
        let asked = self.m.now();
        loop {
            let now = self.m.now();
            let late = now >= asked + ANSWER;
            if !self.nothing(FROM_STATUS, EMPTY)? {
                if self.m.get(FROM) == self.page | PROPERTY {
                    self.took = now - asked;
                    break;
                }
            } else if !late {
                self.m.pause(10 * US);
            }
            if late {
                return Err(Error::Silent);
            }
        }
        self.m.taken_back();
        // The page is looked at once: what is judged is what is handed on.
        let length = text[0];
        for (at, word) in text.iter_mut().enumerate() {
            *word = self.m.load(at);
        }
        if text[1] != DONE {
            return Err(Error::Refused(text[1]));
        }
        if text[0] != length {
            return Err(Error::Length(text[0]));
        }
        self.lost = false;
        Ok(())
    }

    /// Whether this bit of a status says so. A mailbox is not full and empty.
    fn nothing(&mut self, at: u32, bit: u32) -> Result<bool, Error> {
        let status = self.m.get(at);
        if status & FULL != 0 && status & EMPTY != 0 { Err(Error::NoMailbox) } else { Ok(status & bit != 0) }
    }
}

//! What a person is told when the server of the card is gone, and both disks with it (docs/BOARD-CARD-LOSS.md, votes 48
//! and 49), and the wait for it. The news is the end of a pipe that nobody ever writes to: the Warden and the card's server
//! hold its writers, so when the last of them is closed no command can go to the card any more.

#![no_std]

#[cfg(test)]
extern crate std;

pub mod strip;

/// The same on the text console, in the normal session and on the trusted screen.
pub const WORDS: &str = "Both disks are unavailable until restart. Unsaved changes may be lost.";

/// The words on a line of their own, whatever stands on the console's line, and in one piece: only one call stays whole
/// between those of other programs. A terminal in raw mode wants the return as well.
pub const LINE: &str = "\r\nBoth disks are unavailable until restart. Unsaved changes may be lost.\r\n";

/// What a wait at the pipe came back with.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Seen {
    /// Both writers are closed, and nothing was ever written.
    Over,
    /// Nothing yet, and no reason to stop.
    Nothing,
    /// Anything else: a byte, an error, a descriptor that is no pipe.
    Wrong,
}

/// The bits of a poll that asked for something to read, and that did not fail. A file such as /dev/null has its end at once
/// too, but it can always be read, and a pipe that is over cannot.
pub fn seen(ready: i64, bits: i16, hup: i16) -> Seen {
    match (ready, bits) {
        (0, _) => Seen::Nothing,
        (1, b) if b == hup => Seen::Over,
        _ => Seen::Wrong,
    }
}

pub trait World {
    /// Waits as long as it takes.
    fn wait(&mut self) -> Seen;
    /// To the person. Once, and it may take as long as somebody holds the console.
    fn tell(&mut self, line: &str) -> bool;
    /// To the log.
    fn log(&mut self, why: &str);
}

/// Waits for the end and tells it. The exit status: 0 when it was told.
pub fn watch(w: &mut impl World) -> i64 {
    loop {
        match w.wait() {
            Seen::Nothing => {}
            Seen::Over => {
                if w.tell(LINE) {
                    return 0;
                }
                w.log("the card's disks are gone, and the console did not take the sentence");
                return 1;
            }
            Seen::Wrong => {
                w.log("the pipe that tells of the card's end is broken: nobody would be told here");
                return 1;
            }
        }
    }
}

#[cfg(test)]
mod tests;

// What the program is told, and how it talks: everything of it that makes no system call.

use crate::{Disks, Hangup, Server, MOST};

/// The rate of the controller's input clock, out of the two words that stand behind the grant. Whoever starts
/// the program has asked the board for both. A slot at 1.8 V cannot be served: the card in it stays there
/// until its power goes.
pub fn input_hz(words: &[Option<&str>]) -> Result<u32, &'static str> {
    let [Some(rate), Some(volts)] = words else {
        return Err("it wants the rate of the controller's clock and the voltage of its lines, and nothing else");
    };
    if *volts != "emmc2-io-mv=3300" {
        return Err("the card's lines are not known to be at 3.3 V: the machine has to be switched off and on");
    }
    let bad = "the rate of the controller's clock is not one";
    let digits = rate.strip_prefix("emmc2-hz=").ok_or(bad)?;
    if digits.starts_with('0') || !digits.bytes().all(|c| c.is_ascii_digit()) {
        return Err(bad);
    }
    digits.parse().ok().filter(|hz| (200_000..=818_400_000).contains(hz)).ok_or(bad)
}

/// The client's end: bytes both ways, as many at a time as it likes.
pub trait Line {
    /// Waits for some. 0 when there will be no more.
    fn read(&mut self, buf: &mut [u8]) -> Result<usize, ()>;
    fn write(&mut self, buf: &[u8]) -> Result<usize, ()>;
}

/// Why there is nobody to serve any more.
#[derive(Debug, PartialEq, Eq)]
pub enum End {
    /// The client has let go.
    Closed,
    Broken(&'static str),
}

/// Answers the client until it goes, one request after the other. `after` is called behind each, for what is
/// to be said about it.
pub fn talk<D: Disks>(server: &mut Server<D>, line: &mut impl Line, asked: &mut [u8; MOST], answer: &mut [u8; MOST], mut after: impl FnMut(&mut D)) -> End {
    let mut have = 0;
    loop {
        // There is room: a message that is not whole is shorter than the longest.
        match line.read(&mut asked[have..]) {
            Ok(0) if have == 0 => return End::Closed,
            Ok(0) => return End::Broken("the client went in the middle of a message"),
            Ok(n) => have += n,
            Err(()) => return End::Broken("the client cannot be read"),
        }
        let mut at = 0;
        loop {
            let size = match server.frame(&asked[at..have]) {
                Ok(Some(size)) if size <= have - at => size,
                Ok(_) => break,
                Err(Hangup(why)) => return End::Broken(why),
            };
            let mut left = match server.answer(&asked[at..at + size], answer) {
                Ok(n) => &answer[..n],
                Err(Hangup(why)) => return End::Broken(why),
            };
            after(server.disks());
            while !left.is_empty() {
                match line.write(left) {
                    Ok(n) if n > 0 => left = &left[n.min(left.len())..],
                    _ => return End::Broken("the client does not take its answer"),
                }
            }
            at += size;
        }
        asked.copy_within(at..have, 0);
        have -= at;
    }
}

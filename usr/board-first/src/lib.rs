//! The first program of a machine that only looks (docs/BOARD-STORAGE-DESIGN.md section 11, step 1). It starts the
//! Warden once, waits for it, and says how it ended. No disk, no login, no second try.
#![cfg_attr(not(test), no_std)]

use core::fmt::Arguments;

#[cfg(test)]
mod tests;

pub const SECOND: u64 = 1_000_000_000;
/// The Warden gives the owner 10 s to start and 75 s for its look (usr/warden/src/cm4.rs), and finds the board before that.
pub const LONGEST: u64 = 90 * SECOND;

pub enum Seen {
    Runs,
    Ended(i32),
    /// The kernel does not say what became of it.
    Lost,
}

pub trait World {
    /// Whether the Warden was started.
    fn start(&mut self) -> bool;
    fn look(&mut self) -> Seen;
    /// 0 from a clock that cannot be read.
    fn now(&mut self) -> u64;
    fn pause(&mut self);
    fn say(&mut self, what: Arguments);
}

pub fn once(w: &mut impl World) {
    w.say(format_args!("this machine runs from memory. The Warden is started once, and nothing else."));
    let mut before = w.now();
    let end = if before == 0 { None } else { before.checked_add(LONGEST) };
    if let Some(end) = end.filter(|_| w.start()) {
        let mut moves = true;
        loop {
            // The time first: an end that came in time counts, however late it is seen.
            let late = before >= end;
            match w.look() {
                Seen::Ended(0) => w.say(format_args!("the Warden has ended with 0. The look is complete.")),
                Seen::Ended(n) => w.say(format_args!("the Warden has ended with {n}. The look is NOT complete.")),
                Seen::Lost => w.say(format_args!("nobody can say how the Warden ended. The look is NOT complete.")),
                Seen::Runs if late => w.say(format_args!("the Warden still runs after {} s and is left alone. The look is NOT complete.", LONGEST / SECOND)),
                Seen::Runs if !moves => w.say(format_args!("the clock stands still. The Warden still runs and is left alone. The look is NOT complete.")),
                Seen::Runs => {
                    w.pause();
                    let now = w.now();
                    moves = now > before;
                    before = now;
                    continue;
                }
            }
            break;
        }
    } else if end.is_none() {
        w.say(format_args!("the clock cannot be read. The Warden is not started."));
    } else {
        w.say(format_args!("the Warden cannot be started."));
    }
    // It may still run, and print: so nothing is said about what comes.
    w.say(format_args!("RAM diagnostic only. No disk was opened. No login or retry."));
}

// The two disks on the card.

use core::fmt;

use crate::{Disks, Health, Which};
use sdhci::{partitions, Card, Disk, Error, Input, Pace, Regs, Slot, TableError};

pub struct OnCard<R: Regs> {
    card: Card<R>,
    system: Disk,
    pool: Disk,
    /// The last thing that went wrong, until it is told.
    wrong: Option<Error>,
    /// How long the slowest request took. It is told when one takes twice as long, and so not often.
    slowest: u64,
    /// Which one it was, until it is told.
    slow: Option<Asked>,
    /// How many repeated transfers were told of. They are told again when there are twice as many.
    repeated: u32,
    /// The pool was open for writing, and is not any more.
    let_go: bool,
}

/// What a client asked for. Where a slow card is to be told from a slow machine, the line has to say what waited.
#[derive(Clone, Copy)]
enum Asked {
    Read(Which, u64, usize),
    Write(Which, u64, usize),
    Settle,
}

impl fmt::Display for Asked {
    fn fmt(&self, f: &mut fmt::Formatter) -> fmt::Result {
        let (verb, which, off, len) = match *self {
            Asked::Read(which, off, len) => ("read", which, off, len),
            Asked::Write(which, off, len) => ("write", which, off, len),
            Asked::Settle => return write!(f, "to finish what was written"),
        };
        write!(f, "to {verb} {len} bytes at {off} of the {}", match which { Which::System => "system's disk", Which::Pool => "pool" })
    }
}

/// What was good only with help.
struct Repeated((u32, Error));

impl fmt::Display for Repeated {
    fn fmt(&self, f: &mut fmt::Formatter) -> fmt::Result {
        let (n, why) = &self.0;
        write!(f, "{n} request(s) had to be repeated or ended from here and were good then, the last one after this: {why}")
    }
}

/// The last line, and behind the pool's end the same for the time until then. Whoever wants to know whether the slot's lines are good
/// reads the last of them alone, so all that speaks against them is in it, and the words of the good one stand nowhere else.
pub(crate) struct Whole {
    pub(crate) pace: (u32, u32),
    pub(crate) held_back: Option<Error>,
    pub(crate) failed: Option<(u32, Error)>,
    pub(crate) repeated: Option<(u32, Error)>,
}

impl fmt::Display for Whole {
    fn fmt(&self, f: &mut fmt::Formatter) -> fmt::Result {
        let (khz, lines) = (self.pace.0.div_ceil(1000), self.pace.1);
        if self.held_back.is_none() && self.failed.is_none() && self.repeated.is_none() {
            return write!(f, "no request had to be repeated, at {khz} kHz at most over {lines} line(s)");
        }
        write!(f, "NOT CLEAN, at {khz} kHz at most over {lines} line(s)")?;
        if let Some(why) = &self.held_back {
            write!(f, "; held back for this: {why}")?;
        }
        if let Some((n, why)) = &self.failed {
            write!(f, "; {n} request(s) failed for good, the last one with this: {why}")?;
        }
        match self.repeated {
            Some(r) => write!(f, "; {}", Repeated(r)),
            None => Ok(()),
        }
    }
}

const SECOND: u64 = 1_000_000_000;

#[derive(Debug, PartialEq, Eq)]
pub enum NoDisks {
    Card(Error),
    Table(TableError),
}

impl fmt::Display for NoDisks {
    fn fmt(&self, f: &mut fmt::Formatter) -> fmt::Result {
        match self {
            NoDisks::Card(e) => e.fmt(f),
            NoDisks::Table(e) => e.fmt(f),
        }
    }
}

impl<R: Regs> OnCard<R> {
    /// The partitions of a card that has been started.
    pub fn new(card: Card<R>) -> Result<OnCard<R>, NoDisks> {
        let [system, pool] = partitions(card.first(), card.sectors()).map_err(NoDisks::Table)?;
        Ok(OnCard { card, system: Disk::new(system, false), pool: Disk::new(pool, true), wrong: None, slowest: SECOND, slow: None, repeated: 0, let_go: false })
    }

    /// The two disks of the card behind `r`, for reading alone if that is asked for: then no command that writes ever goes to it.
    pub fn start(r: R, input: Input, read_only: bool) -> Result<OnCard<R>, NoDisks> {
        let mut card = Card::start(r, input, Slot::Mute, Pace::Best).map_err(NoDisks::Card)?;
        if read_only {
            card.only_read();
        }
        OnCard::new(card)
    }

    pub fn card(&mut self) -> &mut Card<R> {
        &mut self.card
    }

    /// What kind of card it is, for the console.
    pub fn found(&self, mut say: impl FnMut(fmt::Arguments)) {
        let ((hz, lines), sectors) = (self.card.pace(), self.card.sectors());
        say(format_args!("a card of {} MiB at {} kHz at most over {lines} line(s)", sectors / 2048, hz.div_ceil(1000)));
        say(format_args!("the card names no bus mode of 1.8 V ({:04x})", self.card.modes()));
        if let Some(why) = self.card.held_back() {
            say(format_args!("it is held back for what went wrong with it at its best: {why}"));
        }
        if self.card.read_only() {
            say(format_args!("nothing is written to the card, so nobody can use the disk with the people's files"));
        }
    }

    /// What there is to say about the last request. Each thing is told once.
    pub fn tell(&mut self, mut say: impl FnMut(fmt::Arguments)) {
        if let Some(why) = self.wrong.take() {
            say(format_args!("{why}"));
        }
        if let Some(asked) = self.slow.take() {
            say(format_args!("a request took {} s: {asked}", self.slowest / SECOND));
        }
        let now = self.card.repeated();
        if let Some(now) = now.filter(|r| r.0 / 2 >= self.repeated) {
            self.repeated = now.0;
            say(format_args!("{}", Repeated(now)));
        }
    }

    fn whole(&self) -> Whole {
        let c = &self.card;
        Whole { pace: c.pace(), held_back: c.held_back(), failed: c.never_good(), repeated: c.repeated() }
    }

    /// What is said when the client has gone. It is said each time, for a line that is missing cannot tell why.
    pub fn at_the_end(&self, say: impl FnOnce(fmt::Arguments)) {
        say(format_args!("{}", self.whole()))
    }

    /// The same, once the pool has been let go. A machine that runs from the card keeps the system's disk until its power goes, so
    /// there the client is never gone, and this is the last that anybody hears of the card.
    pub fn without_the_pool(&self, say: impl FnOnce(fmt::Arguments)) {
        if self.let_go {
            say(format_args!("the pool's file is closed: {}", self.whole()))
        }
    }

    fn disk(&self, which: Which) -> Disk {
        match which {
            Which::System => self.system,
            Which::Pool => self.pool,
        }
    }

    fn note<T>(&mut self, asked: Asked, r: Result<T, Error>) -> Result<T, ()> {
        let took = self.card.took();
        if took >= 2 * self.slowest {
            (self.slowest, self.slow) = (took, Some(asked));
        }
        r.map_err(|e| self.wrong = Some(e))
    }
}

impl<R: Regs> Disks for OnCard<R> {
    fn bytes(&self, which: Which) -> u64 {
        self.disk(which).bytes()
    }

    fn writable(&self, which: Which) -> bool {
        self.disk(which).writable() && !self.card.read_only()
    }

    fn read(&mut self, which: Which, off: u64, buf: &mut [u8]) -> Result<usize, ()> {
        let r = self.disk(which).read(&mut self.card, off, buf);
        self.note(Asked::Read(which, off, buf.len()), r)
    }

    fn write(&mut self, which: Which, off: u64, data: &[u8]) -> Result<(), ()> {
        let r = self.disk(which).write(&mut self.card, off, data);
        self.note(Asked::Write(which, off, data.len()), r)
    }

    fn settle(&mut self) -> Result<(), ()> {
        let r = self.card.settle();
        self.note(Asked::Settle, r)
    }

    fn health(&self) -> Health {
        let c = &self.card;
        let ((hz, lines), count) = (c.pace(), |n: Option<(u32, Error)>| n.map_or(0, |n| n.0));
        Health { repeated: count(c.repeated()), failed: count(c.never_good()), held_back: c.held_back().is_some(), khz: hz.div_ceil(1000), lines }
    }

    fn let_go(&mut self) {
        self.let_go = true;
    }

    fn gone(&self) -> bool {
        self.card.gone()
    }
}

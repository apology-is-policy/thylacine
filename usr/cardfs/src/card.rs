// The two disks on the card.

use core::fmt;

use crate::{Disks, Which};
use sdhci::{partitions, Card, Disk, Error, Regs, TableError, SECTOR};

pub struct OnCard<R: Regs> {
    card: Card<R>,
    system: Disk,
    pool: Disk,
    /// The last thing that went wrong, until it is told.
    wrong: Option<Error>,
    /// How long the slowest request took. It is told when one takes twice as long, and so not often.
    slowest: u64,
    slow: bool,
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
    pub fn new(mut card: Card<R>) -> Result<OnCard<R>, NoDisks> {
        let mut first = [0u8; SECTOR];
        card.read(0, &mut first).map_err(NoDisks::Card)?;
        let [system, pool] = partitions(&first, card.sectors()).map_err(NoDisks::Table)?;
        Ok(OnCard { card, system: Disk::new(system, false), pool: Disk::new(pool, true), wrong: None, slowest: SECOND, slow: false })
    }

    pub fn card(&mut self) -> &mut Card<R> {
        &mut self.card
    }

    /// What kind of card it is, for the console.
    pub fn found(&self, mut say: impl FnMut(fmt::Arguments)) {
        let ((hz, lines), sectors) = (self.card.pace(), self.card.sectors());
        say(format_args!("a card of {} MiB at {} kHz over {lines} line(s)", sectors / 2048, hz / 1000));
        if let Some(why) = self.card.held_back() {
            say(format_args!("it is held back for what went wrong with it at its best: {why}"));
        }
        if self.card.read_only() {
            say(format_args!("the card takes no writes, so nobody can use the disk with the people's files"));
        }
    }

    /// What there is to say about the last request. Each thing is told once.
    pub fn tell(&mut self, mut say: impl FnMut(fmt::Arguments)) {
        if let Some(why) = self.wrong.take() {
            say(format_args!("{why}"));
        }
        if core::mem::take(&mut self.slow) {
            say(format_args!("a request took {} s", self.slowest / SECOND));
        }
    }

    fn disk(&self, which: Which) -> Disk {
        match which {
            Which::System => self.system,
            Which::Pool => self.pool,
        }
    }

    fn note<T>(&mut self, r: Result<T, Error>) -> Result<T, ()> {
        let took = self.card.took();
        if took >= 2 * self.slowest {
            (self.slowest, self.slow) = (took, true);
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
        self.note(r)
    }

    fn write(&mut self, which: Which, off: u64, data: &[u8]) -> Result<(), ()> {
        let r = self.disk(which).write(&mut self.card, off, data);
        self.note(r)
    }

    fn settle(&mut self) -> Result<(), ()> {
        let r = self.card.settle();
        self.note(r)
    }
}

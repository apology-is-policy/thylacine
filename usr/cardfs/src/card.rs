// The two disks on the card.

use core::fmt;

use crate::{Disks, Which};
use sdhci::{partitions, Card, Disk, Error, Regs, TableError, SECTOR};

pub struct OnCard<R: Regs> {
    card: Card<R>,
    system: Disk,
    pool: Disk,
    /// The last thing that went wrong, until somebody says it on the console.
    wrong: Option<Error>,
}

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
    /// The partitions of a card that has been started. A card that takes no writes has no pool to write, and
    /// says so when somebody tries.
    pub fn new(mut card: Card<R>) -> Result<OnCard<R>, NoDisks> {
        let mut first = [0u8; SECTOR];
        card.read(0, &mut first).map_err(NoDisks::Card)?;
        let [system, pool] = partitions(&first, card.sectors()).map_err(NoDisks::Table)?;
        Ok(OnCard { card, system: Disk::new(system, false), pool: Disk::new(pool, true), wrong: None })
    }

    pub fn card(&mut self) -> &mut Card<R> {
        &mut self.card
    }

    pub fn wrong(&mut self) -> Option<Error> {
        self.wrong.take()
    }

    fn disk(&self, which: Which) -> Disk {
        match which {
            Which::System => self.system,
            Which::Pool => self.pool,
        }
    }

    fn note<T>(&mut self, r: Result<T, Error>) -> Result<T, ()> {
        r.map_err(|e| self.wrong = Some(e))
    }
}

impl<R: Regs> Disks for OnCard<R> {
    fn bytes(&self, which: Which) -> u64 {
        self.disk(which).bytes()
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

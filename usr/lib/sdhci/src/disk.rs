// One extent of the card as a run of bytes.

use crate::card::{Card, Error, Regs, SECTOR};
use crate::table::Extent;

const S: u64 = SECTOR as u64;

/// A disk that is one extent. It cannot be made to reach beyond it.
#[derive(Clone, Copy, Debug)]
pub struct Disk {
    extent: Extent,
    writable: bool,
}

impl Disk {
    pub fn new(extent: Extent, writable: bool) -> Disk {
        Disk { extent, writable }
    }

    pub fn bytes(&self) -> u64 {
        self.extent.count * S
    }

    pub fn writable(&self) -> bool {
        self.writable
    }

    /// How many bytes at `off` there are for a request of `len`: none at the end or past it.
    fn within(&self, off: u64, len: usize) -> usize {
        self.bytes().saturating_sub(off).min(len as u64) as usize
    }

    /// Reads up to the end of the disk and says how much that was.
    pub fn read<R: Regs>(&self, card: &mut Card<R>, off: u64, buf: &mut [u8]) -> Result<usize, Error> {
        card.request(|card| self.read_in_time(card, off, buf))
    }

    fn read_in_time<R: Regs>(&self, card: &mut Card<R>, off: u64, buf: &mut [u8]) -> Result<usize, Error> {
        let n = self.within(off, buf.len());
        let mut done = 0;
        while done < n {
            let (at, skip) = self.place(off + done as u64);
            let left = n - done;
            if skip == 0 && left >= SECTOR {
                let whole = left / SECTOR * SECTOR;
                card.read(at, &mut buf[done..done + whole])?;
                done += whole;
            } else {
                let mut one = [0u8; SECTOR];
                card.read(at, &mut one)?;
                let part = left.min(SECTOR - skip);
                buf[done..done + part].copy_from_slice(&one[skip..skip + part]);
                done += part;
            }
        }
        Ok(n)
    }

    /// Writes all of `data`, or nothing when it would leave the disk. A sector that it covers in part
    /// keeps the rest of its bytes. After an error any part of the range may have the new bytes, and `Card::settle`
    /// fails from then on.
    pub fn write<R: Regs>(&self, card: &mut Card<R>, off: u64, data: &[u8]) -> Result<(), Error> {
        if !self.writable {
            return Err(Error::ReadOnly);
        }
        if self.within(off, data.len()) != data.len() {
            return Err(Error::Argument);
        }
        card.request(|card| self.write_in_time(card, off, data))
    }

    fn write_in_time<R: Regs>(&self, card: &mut Card<R>, off: u64, data: &[u8]) -> Result<(), Error> {
        let mut done = 0;
        while done < data.len() {
            let (at, skip) = self.place(off + done as u64);
            let left = data.len() - done;
            if skip == 0 && left >= SECTOR {
                let whole = left / SECTOR * SECTOR;
                card.write(at, &data[done..done + whole])?;
                done += whole;
            } else {
                let mut one = [0u8; SECTOR];
                card.read(at, &mut one).map_err(|e| card.lose(e))?;
                let part = left.min(SECTOR - skip);
                one[skip..skip + part].copy_from_slice(&data[done..done + part]);
                card.write(at, &one)?;
                done += part;
            }
        }
        Ok(())
    }

    /// The card's sector for a byte that lies on the disk, and where in the sector it is.
    fn place(&self, off: u64) -> (u64, usize) {
        (self.extent.first + off / S, (off % S) as usize)
    }
}

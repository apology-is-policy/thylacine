// The card's partition table: an MBR of one fixed form (design section 4).

use core::fmt;

use crate::card::SECTOR;

/// Sectors of the card, from `first`, `count` of them.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Extent {
    pub first: u64,
    pub count: u64,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum TableError {
    /// No 55 AA at the end.
    NoTable,
    /// The entry has another type than the one its place wants.
    Type { entry: u8, found: u8 },
    /// It is empty, begins in sector 0, or leaves the card.
    Bounds { entry: u8 },
    /// It overlaps the one before it.
    Overlap { entry: u8 },
}

impl fmt::Display for TableError {
    fn fmt(&self, f: &mut fmt::Formatter) -> fmt::Result {
        match self {
            TableError::NoTable => f.write_str("the card has no partition table"),
            TableError::Type { entry, found } => write!(f, "partition {entry} has the type {found:#04x}, which is not the one for its place"),
            TableError::Bounds { entry } => write!(f, "partition {entry} is empty or leaves the card"),
            TableError::Overlap { entry } => write!(f, "partition {entry} overlaps the one before it"),
        }
    }
}

/// FAT32 with LBA, for the firmware. It is checked and not handed out.
pub const TYPE_FIRMWARE: u8 = 0x0c;
/// Plan 9's. The place says which of the two it is.
pub const TYPE_OURS: u8 = 0x39;

const TYPES: [u8; 3] = [TYPE_FIRMWARE, TYPE_OURS, TYPE_OURS];
const ENTRIES: usize = 446;

fn u32_at(b: &[u8], at: usize) -> u32 {
    u32::from_le_bytes([b[at], b[at + 1], b[at + 2], b[at + 3]])
}

/// The system's extent and the pool's, out of the card's first sector.
pub fn partitions(first: &[u8; SECTOR], sectors: u64) -> Result<[Extent; 2], TableError> {
    if first[510] != 0x55 || first[511] != 0xaa {
        return Err(TableError::NoTable);
    }
    let mut out = [Extent { first: 0, count: 0 }; 3];
    let mut end = 1; // sector 0 is the table's
    for (i, want) in TYPES.iter().enumerate() {
        let (at, entry) = (ENTRIES + i * 16, i as u8 + 1);
        if first[at + 4] != *want {
            return Err(TableError::Type { entry, found: first[at + 4] });
        }
        let e = Extent { first: u32_at(first, at + 8) as u64, count: u32_at(first, at + 12) as u64 };
        // Two 32-bit numbers, so the sum cannot wrap.
        if e.first == 0 || e.count == 0 || e.first + e.count > sectors {
            return Err(TableError::Bounds { entry });
        }
        if e.first < end {
            return Err(TableError::Overlap { entry });
        }
        end = e.first + e.count;
        out[i] = e;
    }
    let last = &first[ENTRIES + 48..ENTRIES + 64];
    if last.iter().any(|b| *b != 0) {
        return Err(TableError::Type { entry: 4, found: last[4] });
    }
    Ok([out[1], out[2]])
}

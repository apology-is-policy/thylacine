// An SD card behind a controller of the SD Host Controller standard, version 3,
// and the partitions on it. docs/BOARD-STORAGE-DESIGN.md sections 4 to 7.
//
// Everything here is by polling. Whoever has the registers brings them as `Regs`.

#![no_std]

#[cfg(any(test, feature = "model"))]
extern crate std;

pub mod card;
pub mod disk;
pub mod table;

#[cfg(any(test, feature = "model"))]
pub mod model;
#[cfg(test)]
mod tests;

pub use card::{Card, Error, Input, Pace, Regs, Slot, SECTOR};
pub use disk::Disk;
pub use table::{partitions, Extent, TableError};

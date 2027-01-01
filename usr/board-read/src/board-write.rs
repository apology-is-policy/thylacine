// /bin/joey of an image that writes known bytes to known places of a card that may be lost, and reads them back
// (docs/BOARD-STORAGE-DESIGN.md section 13). What it does is in write.rs. It is in no other image.

#![no_std]
#![no_main]

extern crate alloc;

mod hand;
mod machine;

use board_read::write::{once, Hand, Plan, CHUNK};
use hand::warden;
use libthyla_rs::{t_fsync, t_pwrite, T_ORDWR};
use machine::{line, shut, stay, Machine};

#[global_allocator]
static GLOBAL_ALLOCATOR: libthyla_rs::alloc::ThylaAlloc = libthyla_rs::alloc::ThylaAlloc;

const NAME: &str = "board-write: ";
/// What tools/board-write-card.py wrote beside the card, in the image.
const WRITTEN: &str = "/board-write.card";
/// Where partition 3 is in the two of a session.
const POOL: usize = 1;
static mut ROOM: [u8; 2 * CHUNK] = [0; 2 * CHUNK];

impl Hand for Machine {
    fn open_both(&mut self) -> Option<u64> {
        // The server gives each partition to one at a time.
        shut(&mut self.parts[POOL]);
        self.take(POOL, T_ORDWR)
    }
    fn write(&mut self, at: u64, bytes: &[u8]) -> i64 {
        // SAFETY: the pointer and the length are the slice's.
        unsafe { t_pwrite(self.parts[POOL], bytes.as_ptr(), bytes.len(), at as i64) }
    }
    fn settle(&mut self) -> i64 {
        // SAFETY: a handle of this program's.
        unsafe { t_fsync(self.parts[POOL], 0) }
    }
    fn health<'a>(&mut self, into: &'a mut [u8]) -> Option<&'a [u8]> {
        let len = self.card_says(into)?;
        Some(&into[..len])
    }
}

#[no_mangle]
pub extern "C" fn rs_main() -> i64 {
    // SAFETY: this program has one thread, and nothing else names ROOM.
    let room = unsafe { &mut *(&raw mut ROOM) };
    once(line(WRITTEN).and_then(|t| Plan::read(&t)), room, &mut Machine::new());
    stay()
}

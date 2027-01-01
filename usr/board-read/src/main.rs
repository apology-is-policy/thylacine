// /bin/joey of an image that only reads a card (docs/BOARD-STORAGE-DESIGN.md section 11, step 2). What it does is in lib.rs.
// The Warden gets what the board's owner, the card's server and the keeper of a shutdown are started with.

#![no_std]
#![no_main]

extern crate alloc;

mod machine;

use board_read::{once, Card};
use libthyla_rs::fs::File;
use libthyla_rs::process::{Child, Command, Stdio};
use libthyla_rs::{T_CAP_HW_CREATE, T_CAP_POWER, T_CAP_TCB_DIAL, T_SPAWN_PERM_MAY_POST_SERVICE};
use machine::{line, stay, Machine};

#[global_allocator]
static GLOBAL_ALLOCATOR: libthyla_rs::alloc::ThylaAlloc = libthyla_rs::alloc::ThylaAlloc;

const NAME: &str = "board-read: ";
/// What tools/board-read-card.py wrote beside the card, in the image.
const WRITTEN: &str = "/board-read.card";
static mut ROOM: [u8; 64 * 1024] = [0; 64 * 1024];

fn warden() -> Option<(Child, Option<File>)> {
    let mut warden = Command::new("/bin/warden");
    // There is nobody to tell of the card's end here: this program looks at the Warden behind each read.
    warden.arg("card-notice=none").stdin(Stdio::Null).stdout(Stdio::Piped).stderr(Stdio::Null);
    warden.caps(T_CAP_HW_CREATE | T_CAP_POWER | T_CAP_TCB_DIAL).perm(T_SPAWN_PERM_MAY_POST_SERVICE);
    Some((warden.spawn().ok()?, None))
}

#[no_mangle]
pub extern "C" fn rs_main() -> i64 {
    // SAFETY: this program has one thread, and nothing else names ROOM.
    let room = unsafe { &mut *(&raw mut ROOM) };
    once(line(WRITTEN).and_then(|t| Card::read(&t)), room, &mut Machine::new());
    stay()
}

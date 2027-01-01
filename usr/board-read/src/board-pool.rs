// /bin/joey of an image that has Stratum's own server write files to a card that may be lost, and read them back (docs/BOARD-STORAGE-DESIGN.md
// section 14). What it does is in pool/course.rs. It is in no other image.

#![no_std]
#![no_main]

extern crate alloc;

mod hand;
mod machine;
mod worker;

use alloc::vec::Vec;
use core::fmt;

use board_read::pool::course::{arguments, once, Board, Job, Living, Plan};
use board_read::write::Leave;
use board_read::{Heard, Others, Seen, World};
use hand::warden;
use libthyla_rs::fs::File;
use libthyla_rs::process::{pipe, Child, Command, Stdio};
use libthyla_rs::{T_CAP_CSPRNG_READ, T_SPAWN_PERM_MAY_POST_SERVICE};
use machine::{hear, line, lives, stay, Machine};

#[global_allocator]
static GLOBAL_ALLOCATOR: libthyla_rs::alloc::ThylaAlloc = libthyla_rs::alloc::ThylaAlloc;

const NAME: &str = "board-pool: ";
/// What the card's maker wrote beside the card, in the image.
const WRITTEN: &str = "/board-pool.card";

/// What the thread with the clock has. The worker has both sessions.
struct Clock {
    machine: Machine,
    server: Option<Child>,
    /// What the pool's server says.
    says: Option<File>,
    /// What it ended with. The kernel says that once.
    ended: Option<i32>,
}

impl World for Clock {
    fn now(&mut self) -> u64 {
        self.machine.now()
    }
    fn pause(&mut self) {
        self.machine.pause()
    }
    fn say(&mut self, what: fmt::Arguments) {
        self.machine.say(what)
    }
    fn start(&mut self) -> bool {
        worker::start() && self.machine.start()
    }
    fn look(&mut self) -> Seen {
        self.machine.look()
    }
    fn others(&mut self) -> Option<Others> {
        self.machine.others()
    }
    fn hear(&mut self, into: &mut [u8]) -> Heard {
        self.machine.hear(into)
    }
}

impl Leave for Clock {
    fn ask(&mut self) -> bool {
        self.machine.ask()
    }
    fn quiet(&mut self) -> bool {
        self.machine.quiet()
    }
}

impl Board for Clock {
    fn begin(&mut self, job: Job, room: Vec<u8>) {
        worker::begin(job, room)
    }
    fn answer(&mut self) -> Option<(i64, Vec<u8>)> {
        worker::answer()
    }
    fn serve(&mut self, write: bool) -> bool {
        (self.server, self.says, self.ended) = (None, None, None);
        let Ok((hears, says)) = pipe() else { return false };
        let (Ok(input), Ok(output)) = (says.try_clone(), says.try_clone()) else { return false };
        let mut server = Command::new("/bin/stratumd");
        server.args(arguments(write).iter().copied()).stdin(Stdio::File(input)).stdout(Stdio::File(output)).stderr(Stdio::File(says));
        // Descriptor 3 is its disk, and libsodium's own start wants the right.
        server.inherit_fd(worker::part() as i32).caps(T_CAP_CSPRNG_READ).perm(T_SPAWN_PERM_MAY_POST_SERVICE);
        (self.server, self.says) = (server.spawn().ok(), Some(hears));
        self.server.is_some()
    }
    fn server(&mut self) -> Seen {
        if self.ended.is_none() {
            match self.server.as_mut().map(Child::try_wait) {
                Some(Ok(None)) => return Seen::Runs,
                Some(Ok(Some(status))) => self.ended = Some(status.raw()),
                _ => {}
            }
        }
        self.ended.map_or(Seen::Lost, Seen::Ended)
    }
    fn pid(&mut self) -> u32 {
        self.server.as_ref().map_or(0, |s| s.pid() as u32)
    }
    fn says(&mut self, into: &mut [u8]) -> Heard {
        hear(&mut self.says, into)
    }
    fn kill(&mut self) {
        // Whether it ended is looked for, and not whether this was taken.
        let _ = self.server.as_ref().map(Child::kill);
    }
    fn living(&mut self) -> Option<Living> {
        let [pool, card, owner, warden] = lives(["stratumd", "cardfs", "board-owner", "warden"])?;
        Some(Living { pool, card, owner, warden })
    }
}

#[no_mangle]
pub extern "C" fn rs_main() -> i64 {
    once(line(WRITTEN).and_then(|t| Plan::read(&t)), &mut Clock { machine: Machine::new(), server: None, says: None, ended: None });
    stay()
}

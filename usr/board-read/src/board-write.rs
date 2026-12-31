// /bin/joey of an image that writes known bytes to known places of a card that may be lost, and reads them back
// (docs/BOARD-STORAGE-DESIGN.md section 13). What it does is in write.rs. It is in no other image.

#![no_std]
#![no_main]

extern crate alloc;

mod machine;

use board_read::write::{once, Hand, Plan, CHUNK};
use libthyla_rs::fs::File;
use libthyla_rs::io::Write as _;
use libthyla_rs::poll::{PollEvents, PollSet, PollTimeout};
use libthyla_rs::process::{pipe, Child, Command, Stdio};
use libthyla_rs::{
    t_fsync, t_pwrite, t_read, T_CAP_HW_CREATE, T_CAP_POWER, T_CAP_TCB_DIAL, T_OREAD, T_ORDWR, T_SPAWN_PERM_MAY_POST_SERVICE,
};
use machine::{line, shut, stay, Machine};

#[global_allocator]
static GLOBAL_ALLOCATOR: libthyla_rs::alloc::ThylaAlloc = libthyla_rs::alloc::ThylaAlloc;

const NAME: &str = "board-write: ";
/// What tools/board-write-card.py wrote beside the card, in the image.
const WRITTEN: &str = "/board-write.card";
/// Where partition 3 is in the two of a session.
const POOL: usize = 1;
static mut ROOM: [u8; 2 * CHUNK] = [0; 2 * CHUNK];

fn warden() -> Option<(Child, Option<File>)> {
    let (hears, holds) = pipe().ok()?;
    let mut warden = Command::new("/bin/warden");
    warden.arg("card-notice=3,4").inherit_fd(hears.as_raw_fd()).inherit_fd(holds.as_raw_fd());
    warden.stdin(Stdio::Piped).stdout(Stdio::Piped).stderr(Stdio::Null);
    warden.caps(T_CAP_HW_CREATE | T_CAP_POWER | T_CAP_TCB_DIAL).perm(T_SPAWN_PERM_MAY_POST_SERVICE);
    // `holds` goes with this function: with one end of it here nobody would hear of the server's end.
    Some((warden.spawn().ok()?, Some(hears)))
}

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
        let mut fd = self.open_name(b"health", T_OREAD);
        let mut len = 0;
        let whole = fd >= 0
            && loop {
                // SAFETY: the pointer and the length are those of what is left of the slice.
                match unsafe { t_read(fd, into[len..].as_mut_ptr(), into.len() - len) } {
                    0 => break len < into.len(),
                    n if n > 0 && n as usize <= into.len() - len => len += n as usize,
                    _ => break false,
                }
            };
        shut(&mut fd);
        whole.then_some(&into[..len])
    }
    fn ask(&mut self) -> bool {
        // The end stays open: the Warden takes one that closes before its answer for a client that has gone.
        self.warden.as_mut().and_then(|w| w.stdin.as_mut()).is_some_and(|to| to.write_all(b"?").is_ok())
    }
    fn quiet(&mut self) -> bool {
        let Some(notice) = self.notice.as_ref() else { return false };
        let mut set = PollSet::with_capacity(1);
        set.add(notice, PollEvents::READ);
        set.poll(PollTimeout::Zero).is_ok_and(|mut events| events.next().is_none())
    }
}

#[no_mangle]
pub extern "C" fn rs_main() -> i64 {
    // SAFETY: this program has one thread, and nothing else names ROOM.
    let room = unsafe { &mut *(&raw mut ROOM) };
    once(line(WRITTEN).and_then(|t| Plan::read(&t)), room, &mut Machine::new());
    stay()
}

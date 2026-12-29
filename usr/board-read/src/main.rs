// /bin/joey of an image that only reads a card (docs/BOARD-STORAGE-DESIGN.md section 11, step 2). What it does is in lib.rs.
// The Warden gets what the board's owner, the card's server and the keeper of a shutdown are started with.

#![no_std]
#![no_main]

extern crate alloc;

use core::fmt;

use board_read::{once, Card, Heard, Others, Seen, World, PARTS, SECOND};
use libthyla_rs::fs::File;
use libthyla_rs::io::Read as _;
use libthyla_rs::poll::{PollEvents, PollSet, PollTimeout};
use libthyla_rs::process::{Child, Command, Stdio};
use libthyla_rs::procs::{self, State};
use libthyla_rs::time::{monotonic_ns, sleep, Duration};
use libthyla_rs::{
    t_attach_9p_srv, t_close, t_fstat, t_open, t_pread, t_putstr, t_walk_open, T_CAP_HW_CREATE, T_CAP_POWER, T_CAP_TCB_DIAL, T_OREAD, T_ORDWR,
    T_SPAWN_PERM_MAY_POST_SERVICE, T_WALK_OPEN_FROM_ROOT,
};

#[global_allocator]
static GLOBAL_ALLOCATOR: libthyla_rs::alloc::ThylaAlloc = libthyla_rs::alloc::ThylaAlloc;

/// What tools/board-read-card.py wrote beside the card, in the image.
const WRITTEN: &str = "/board-read.card";
const SERVER: &str = "/srv/card";
static mut ROOM: [u8; 64 * 1024] = [0; 64 * 1024];

struct Machine {
    warden: Option<Child>,
    output: Option<File>,
    /// The connection, the root of the session, and the two partitions. Below 0: not open.
    session: [i64; 2],
    parts: [i64; 2],
}

fn shut(fd: &mut i64) {
    if *fd >= 0 {
        // SAFETY: a handle of this program's, and this was its only name.
        unsafe { t_close(*fd) };
    }
    *fd = -1;
}

impl World for Machine {
    fn now(&mut self) -> u64 {
        monotonic_ns()
    }
    fn pause(&mut self) {
        let _ = sleep(Duration::from_millis(100));
    }
    fn say(&mut self, what: fmt::Arguments) {
        // In one call: between two, another program's line can land in the middle of this one.
        let _ = t_putstr(&alloc::format!("board-read: {what}\n"));
    }
    fn start(&mut self) -> bool {
        let mut warden = Command::new("/bin/warden");
        // There is nobody to tell of the card's end here: this program looks at the Warden behind each read.
        warden.arg("card-notice=none").stdin(Stdio::Null).stdout(Stdio::Piped).stderr(Stdio::Null);
        warden.caps(T_CAP_HW_CREATE | T_CAP_POWER | T_CAP_TCB_DIAL).perm(T_SPAWN_PERM_MAY_POST_SERVICE);
        self.warden = warden.spawn().ok();
        self.output = self.warden.as_mut().and_then(|w| w.stdout.take());
        self.output.is_some()
    }
    fn look(&mut self) -> Seen {
        match self.warden.as_mut().map(Child::try_wait) {
            Some(Ok(None)) => Seen::Runs,
            Some(Ok(Some(status))) => Seen::Ended(status.raw()),
            _ => Seen::Lost,
        }
    }
    fn others(&mut self) -> Option<Others> {
        let all = procs::list().ok()?;
        let lives = |name: &str| all.iter().any(|p| p.state != State::Zombie && p.name == name);
        Some(Others { server: lives("cardfs"), owner: lives("board-owner") })
    }
    fn hear(&mut self, into: &mut [u8]) -> Heard {
        let Some(output) = self.output.as_mut() else { return Heard::Broken };
        let mut set = PollSet::with_capacity(1);
        set.add(output, PollEvents::READ);
        match set.poll(PollTimeout::Zero).map(|mut events| events.next().is_some()) {
            Ok(false) => return Heard::Nothing,
            Ok(true) => {}
            Err(_) => return Heard::Broken,
        }
        match output.read(into) {
            Ok(0) => Heard::End,
            Ok(n) => Heard::Bytes(n),
            Err(_) => Heard::Broken,
        }
    }
    fn attach(&mut self) -> bool {
        // SAFETY: the pointer and the length are the name's. The other two arguments are a handle and an empty name.
        unsafe {
            self.session[0] = t_open(T_WALK_OPEN_FROM_ROOT, SERVER.as_ptr(), SERVER.len(), T_ORDWR);
            if self.session[0] >= 0 {
                // Each read has to be one of the card. The kernel would keep pages of a strict session too, but only of a
                // server that has answered Twalkgetattr, and /cardfs refuses that (usr/cardfs/src/lib.rs).
                self.session[1] = t_attach_9p_srv(self.session[0], core::ptr::null(), 0, 0, 0);
            }
        }
        self.session[1] >= 0
    }
    fn open_to_write(&mut self, which: usize) -> i64 {
        let mut fd = self.walk(which, T_ORDWR);
        let errno = if fd < 0 { -fd } else { 0 };
        shut(&mut fd);
        errno
    }
    fn open(&mut self, which: usize) -> Option<u64> {
        self.parts[which] = self.walk(which, T_OREAD);
        // The kernel's record, 88 bytes. The size is its first word (libthyla_rs::fs::Metadata pins both).
        let mut stat = [0u64; 11];
        // SAFETY: the record is this function's own.
        let told = self.parts[which] >= 0 && unsafe { t_fstat(self.parts[which], stat.as_mut_ptr().cast()) } == 0;
        told.then_some(stat[0])
    }
    fn read(&mut self, which: usize, at: u64, into: &mut [u8]) -> i64 {
        // SAFETY: the pointer and the length are the slice's.
        unsafe { t_pread(self.parts[which], into.as_mut_ptr(), into.len(), at as i64) }
    }
    fn close(&mut self) {
        self.parts.iter_mut().for_each(shut);
        self.session.iter_mut().rev().for_each(shut);
    }
}

impl Machine {
    fn walk(&self, which: usize, how: u32) -> i64 {
        let name = [b'0' + PARTS[which] as u8];
        // SAFETY: the pointer and the length are the name's.
        unsafe { t_walk_open(self.session[1], name.as_ptr(), 1, how) }
    }
}

fn written() -> Option<Card> {
    let mut text = [0; 128];
    let mut file = File::open(WRITTEN).ok()?;
    let mut len = 0;
    while len < text.len() {
        match file.read(&mut text[len..]).ok()? {
            0 => return Card::read(&text[..len]),
            n => len += n,
        }
    }
    None
}

#[no_mangle]
pub extern "C" fn rs_main() -> i64 {
    // SAFETY: this program has one thread, and nothing else names ROOM.
    let room = unsafe { &mut *(&raw mut ROOM) };
    once(written(), room, &mut Machine { warden: None, output: None, session: [-1; 2], parts: [-1; 2] });
    // The kernel ends the machine with its first program, and the console would lose what it has not sent yet.
    loop {
        let _ = sleep(Duration::from_nanos(3600 * SECOND));
    }
}

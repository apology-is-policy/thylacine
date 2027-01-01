// What the programs of this crate do with the machine: the Warden, the session with the card's server, the console.
// `NAME` stands before each of their lines, whole, for the packers know the programs by it.

use alloc::boxed::Box;
use core::fmt;

use board_read::{Heard, Others, Seen, Session, World, PARTS};
use libthyla_rs::fs::File;
use libthyla_rs::io::Read as _;
use libthyla_rs::poll::{PollEvents, PollSet, PollTimeout};
use libthyla_rs::process::Child;
use libthyla_rs::procs::{self, State};
use libthyla_rs::time::{monotonic_ns, sleep, Duration};
use libthyla_rs::{t_attach_9p_srv, t_close, t_fstat, t_open, t_pread, t_putstr, t_walk_open, T_OREAD, T_ORDWR, T_WALK_OPEN_FROM_ROOT};

use super::{warden, NAME};

const SERVER: &str = "/srv/card";
/// What stands for a descriptor that is not open (EBADF). With -1 the kernel would look for a name among this machine's own files (T_WALK_OPEN_FROM_ROOT).
pub const SHUT: i64 = -9;

pub struct Machine {
    pub warden: Option<Child>,
    output: Option<File>,
    /// The end of a pipe that the card's server holds the other end of, where this program listens to its end itself.
    pub notice: Option<File>,
    /// The connection, the root of the session, and the two partitions. SHUT: not open.
    pub session: [i64; 2],
    pub parts: [i64; 2],
}

pub fn shut(fd: &mut i64) {
    if *fd >= 0 {
        // SAFETY: a handle of this program's, and this was its only name.
        unsafe { t_close(*fd) };
    }
    *fd = SHUT;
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
        let _ = t_putstr(&alloc::format!("{NAME}{what}\n"));
    }
    fn start(&mut self) -> bool {
        let Some((child, notice)) = warden() else { return false };
        (self.warden, self.notice) = (Some(child), notice);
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
        let [server, owner] = lives(["cardfs", "board-owner"])?;
        Some(Others { server, owner })
    }
    fn hear(&mut self, into: &mut [u8]) -> Heard {
        hear(&mut self.output, into)
    }
}

impl Session for Machine {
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
        let there = self.session[1] >= 0;
        if !there {
            self.close();
        }
        there
    }
    fn open_to_write(&mut self, which: usize) -> i64 {
        let mut fd = self.walk(which, T_ORDWR);
        let errno = if fd < 0 { -fd } else { 0 };
        shut(&mut fd);
        errno
    }
    fn open(&mut self, which: usize) -> Option<u64> {
        self.take(which, T_OREAD)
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
    pub fn new() -> Machine {
        Machine { warden: None, output: None, notice: None, session: [SHUT; 2], parts: [SHUT; 2] }
    }

    fn walk(&self, which: usize, how: u32) -> i64 {
        self.open_name(&[b'0' + PARTS[which] as u8], how)
    }

    /// A name of the card's server, or an errno below 0.
    pub fn open_name(&self, name: &[u8], how: u32) -> i64 {
        // SAFETY: the pointer and the length are the name's.
        unsafe { t_walk_open(self.session[1], name.as_ptr(), name.len(), how) }
    }

    /// Partition `which`, opened like this: how many bytes it has.
    pub fn take(&mut self, which: usize, how: u32) -> Option<u64> {
        self.parts[which] = self.walk(which, how);
        // The kernel's record, 88 bytes. The size is its first word (libthyla_rs::fs::Metadata pins both).
        let mut stat = [0u64; 11];
        // SAFETY: the record is this function's own.
        let told = self.parts[which] >= 0 && unsafe { t_fstat(self.parts[which], stat.as_mut_ptr().cast()) } == 0;
        told.then_some(stat[0])
    }
}

/// Which programs of these names run. None: the kernel does not say.
pub fn lives<const N: usize>(names: [&str; N]) -> Option<[bool; N]> {
    let all = procs::list().ok()?;
    Some(names.map(|name| all.iter().any(|p| p.state != State::Zombie && p.name == name)))
}

/// What there is in the pipe, without waiting for more.
pub fn hear(pipe: &mut Option<File>, into: &mut [u8]) -> Heard {
    let Some(pipe) = pipe.as_mut() else { return Heard::Broken };
    let mut set = PollSet::with_capacity(1);
    set.add(pipe, PollEvents::READ);
    match set.poll(PollTimeout::Zero).map(|mut events| events.next().is_some()) {
        Ok(false) => return Heard::Nothing,
        Ok(true) => {}
        Err(_) => return Heard::Broken,
    }
    match pipe.read(into) {
        Ok(0) => Heard::End,
        Ok(n) => Heard::Bytes(n),
        Err(_) => Heard::Broken,
    }
}

/// The one line that the card's maker left in the image: at most 127 bytes.
pub fn line(of: &str) -> Option<Box<[u8]>> {
    let mut text = [0; 128];
    let mut file = File::open(of).ok()?;
    let mut len = 0;
    while len < text.len() {
        match file.read(&mut text[len..]).ok()? {
            0 => return Some(text[..len].into()),
            n => len += n,
        }
    }
    None
}

/// The kernel ends the machine with its first program, and the console would lose what it has not sent yet.
pub fn stay() -> ! {
    loop {
        let _ = sleep(Duration::from_nanos(3600 * board_read::SECOND));
    }
}

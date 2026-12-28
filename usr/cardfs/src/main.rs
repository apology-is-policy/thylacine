// /cardfs -- the SD card's server (docs/BOARD-STORAGE-DESIGN.md).
//
// Warden-bound ("brcm,bcm2711-emmc2", persistent, never started again). probe takes the controller and the
// card; serve posts /srv/card for the first program, and for it alone, and once: whoever asks later finds
// nobody. It opens the two disks and hands them on, and they live as long as this connection does.
//
// Two words stand behind the grant, from whoever knows the board: the rate of the controller's input clock
// and the voltage of the card's lines (boot::input_hz).
//
// From READY on nothing is allocated here: this program serves the disk that memory may have to be got from.
// So a sentence is made on the stack. Sentences go to the console, stdout has the warden's READY line alone.

#![no_std]
#![no_main]

use core::fmt::{self, Write as _};

use cardfs::boot::{input_hz, talk, End, Line};
use cardfs::card::{NoDisks, OnCard};
use cardfs::{Server, MOST};
use libdriver::driver::{map_mmio, run, Driver, DriverVa};
use libdriver::resource::BoundResources;
use libdriver::Error;
use libthyla_rs::hardware::Mmio;
use libthyla_rs::io::Write as _;
use libthyla_rs::{
    env, t_close, t_open, t_putstr, t_read, t_srv_accept, t_srv_peer, t_walk_create, t_write, time, TSrvPeerInfo, T_OPATH, T_OREAD,
    T_WALK_CREATE_DMSRVBULK, T_WALK_OPEN_FROM_ROOT,
};
use sdhci::{Card, Pace, Regs, Slot};

#[global_allocator]
static GLOBAL_ALLOCATOR: libthyla_rs::alloc::ThylaAlloc = libthyla_rs::alloc::ThylaAlloc;

/// The first program, which makes the root.
const FIRST: u32 = 1;
/// So many sentences about the card, and then no more: a card that is gone fails every request.
const SENTENCES: u32 = 32;

struct Text {
    at: usize,
    buf: [u8; 240],
}

impl fmt::Write for Text {
    fn write_str(&mut self, s: &str) -> fmt::Result {
        for c in s.chars().filter(|c| c.is_ascii()) {
            if self.at < self.buf.len() - 1 {
                self.buf[self.at] = c as u8;
                self.at += 1;
            }
        }
        Ok(())
    }
}

fn say(what: fmt::Arguments) {
    let mut t = Text { at: 0, buf: [0; 240] };
    let _ = write!(t, "cardfs: {what}");
    t.buf[t.at] = b'\n';
    if let Ok(s) = core::str::from_utf8(&t.buf[..=t.at]) {
        let _ = t_putstr(s);
    }
}

struct Window {
    mmio: Mmio,
    /// Where the controller starts in the pages that are mapped.
    at: usize,
}

impl Regs for Window {
    fn get(&mut self, at: u32) -> u32 {
        self.mmio.read_u32(self.at + at as usize)
    }
    fn set(&mut self, at: u32, value: u32) {
        self.mmio.write_u32(self.at + at as usize, value)
    }
    fn now(&mut self) -> u64 {
        time::monotonic_ns()
    }
    fn pause(&mut self, ns: u64) {
        let end = self.now().saturating_add(ns);
        // The kernel's own clock goes round once a millisecond.
        if ns >= 1_000_000 {
            let _ = time::sleep(time::Duration::from_nanos(ns));
        }
        while self.now() < end {
            core::hint::spin_loop();
        }
    }
}

struct Client(i64);

impl Line for Client {
    fn read(&mut self, buf: &mut [u8]) -> Result<usize, ()> {
        // SAFETY: the pointer and the length are the buffer's.
        usize::try_from(unsafe { t_read(self.0, buf.as_mut_ptr(), buf.len()) }).map_err(|_| ())
    }
    fn write(&mut self, buf: &[u8]) -> Result<usize, ()> {
        // SAFETY: the pointer and the length are the buffer's.
        usize::try_from(unsafe { t_write(self.0, buf.as_ptr(), buf.len()) }).map_err(|_| ())
    }
}

struct CardServer(OnCard<Window>);

impl Driver for CardServer {
    fn probe(res: &BoundResources) -> Result<Self, Error> {
        let args = env::args();
        let words = [args.get_str(2), args.get_str(3)];
        let words = if args.len() == 4 { &words[..] } else { &[] };
        let hz = input_hz(words).map_err(|why| {
            say(format_args!("{why}"));
            Error::BadField
        })?;
        let &(base, len) = res.mmio.first().ok_or(Error::NoSuchResource)?;
        if len < 0x100 {
            return Err(Error::NoSuchResource);
        }
        let mmio = map_mmio(res, 0, &mut DriverVa::new())?;
        let window = Window { mmio, at: (base & 0xfff) as usize };
        let disks = Card::start(window, hz, Slot::Mute, Pace::Best).map_err(NoDisks::Card).and_then(OnCard::new);
        let mut disks = disks.map_err(|why| {
            say(format_args!("the controller at {base:#x}: {why}"));
            Error::Hardware
        })?;
        let ((hz, lines), sectors) = (disks.card().pace(), disks.card().sectors());
        say(format_args!("a card of {} MiB at {} kHz over {lines} line(s)", sectors / 2048, hz / 1000));
        if let Some(why) = disks.card().held_back() {
            say(format_args!("it is held back for what went wrong with it at its best: {why}"));
        }
        Ok(CardServer(disks))
    }

    fn serve(self, _res: &BoundResources) -> Result<(), Error> {
        static mut ASKED: [u8; MOST] = [0; MOST];
        static mut ANSWER: [u8; MOST] = [0; MOST];
        let mut server = Server::new(self.0);
        let listener = post().ok_or_else(|| {
            say(format_args!("/srv/card cannot be posted"));
            Error::Hardware
        })?;
        if libthyla_rs::io::stdout().write_all(b"READY\n").is_err() {
            say(format_args!("the readiness line is not written"));
        }
        let mut client = first(listener)?;
        // SAFETY: this runs once, and nothing else names the two.
        let (asked, answer) = unsafe { (&mut *(&raw mut ASKED), &mut *(&raw mut ANSWER)) };
        let mut left = SENTENCES;
        let end = talk(&mut server, &mut client, asked, answer, |disks| {
            if let Some(why) = disks.wrong().filter(|_| left > 0) {
                left -= 1;
                say(format_args!("{why}{}", if left == 0 { " (no more of these are told)" } else { "" }));
            }
        });
        match end {
            End::Closed => Ok(()),
            End::Broken(why) => {
                say(format_args!("{why}; both disks are gone until the machine starts again"));
                Err(Error::Hardware)
            }
        }
    }
}

fn post() -> Option<i64> {
    // SAFETY: the names are literals with their own lengths.
    unsafe {
        let srv = t_open(T_WALK_OPEN_FROM_ROOT, b"/srv".as_ptr(), 4, T_OPATH);
        if srv < 0 {
            return None;
        }
        let listener = t_walk_create(srv, b"card".as_ptr(), 4, T_OREAD, T_WALK_CREATE_DMSRVBULK);
        t_close(srv);
        (listener >= 0).then_some(listener)
    }
}

/// Waits for the first program and takes nobody else, then or later.
fn first(listener: i64) -> Result<Client, Error> {
    loop {
        // SAFETY: system calls on handles of this program, and a record of its own.
        unsafe {
            let h = t_srv_accept(listener);
            if h < 0 {
                say(format_args!("nobody can be waited for: {h}"));
                return Err(Error::Hardware);
            }
            let mut peer = TSrvPeerInfo::default();
            if t_srv_peer(h, &mut peer) == 0 && peer.alive == 1 && peer.pid == FIRST {
                t_close(listener);
                return Ok(Client(h));
            }
            say(format_args!("program {} is not served", peer.pid));
            t_close(h);
        }
    }
}

#[no_mangle]
pub extern "C" fn rs_main() -> i64 {
    run::<CardServer>()
}

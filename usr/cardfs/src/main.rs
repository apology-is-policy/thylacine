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
// Sentences go to the console, stdout has the warden's READY line alone. From READY on another thread says them,
// for the console can make who writes to it wait, and both disks would wait with it.

#![no_std]
#![no_main]

use core::fmt;

use cardfs::boot::{input_hz, talk, End, Line, Pen, Reader, Said, Text};
use cardfs::card::{NoDisks, OnCard};
use cardfs::{Server, MOST};
use libdriver::driver::{map_mmio, run, Driver, DriverVa};
use libdriver::resource::BoundResources;
use libdriver::Error;
use libthyla_rs::hardware::Mmio;
use libthyla_rs::io::Write as _;
use libthyla_rs::service_worker::{Control, ServiceWorker};
use libthyla_rs::{
    env, t_close, t_open, t_poll, t_putstr, t_read, t_srv_accept, t_srv_peer, t_walk_create, t_write, time, TPollFd, TSrvPeerInfo, T_OPATH, T_OREAD, T_POLLIN,
    T_WALK_CREATE_DMSRVBULK, T_WALK_CREATE_DMSRVBYTE, T_WALK_OPEN_FROM_ROOT,
};
use sdhci::{Card, Pace, Regs, Slot};

#[global_allocator]
static GLOBAL_ALLOCATOR: libthyla_rs::alloc::ThylaAlloc = libthyla_rs::alloc::ThylaAlloc;

/// The first program, which makes the root.
const FIRST: u32 = 1;

fn say(what: fmt::Arguments) {
    let _ = t_putstr(Text::line(what).as_str());
}

/// The thread that serves nobody: it says what the server leaves, and may wait for the console as long as that takes.
fn speak(said: &Reader<'static>, control: &Control) -> Result<(), libthyla_rs::err::Error> {
    control.ready()?;
    let mut more = TPollFd { fd: control.stop_fd(), events: T_POLLIN, revents: 0 };
    let mut at = 0;
    loop {
        // SAFETY: one record of its own.
        unsafe { t_poll(&mut more, 1, -1) };
        control.drain_wake()?;
        let over = control.stopping();
        while let Some(line) = said.get(at) {
            let _ = t_putstr(line);
            at += 1;
        }
        if over {
            return Ok(());
        }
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
        static mut SAID: Said = Said::new();
        let mut server = Server::new(self.0);
        // SAFETY: this runs once, and nothing else names the three.
        let (asked, answer, said) = unsafe { (&mut *(&raw mut ASKED), &mut *(&raw mut ANSWER), &mut *(&raw mut SAID)) };
        let (mut pen, reader) = said.split();
        let mut speaker = ServiceWorker::new(reader, speak).map_err(|e| {
            say(format_args!("no thread for what there will be to say: {e:?}"));
            Error::Hardware
        })?;
        let listener = post().ok_or_else(|| {
            say(format_args!("/srv/card cannot be posted"));
            Error::Hardware
        })?;
        if libthyla_rs::io::stdout().write_all(b"READY\n").is_err() {
            say(format_args!("the readiness line is not written"));
        }
        let served = first(listener, &mut pen, &speaker).map(|mut client| {
            let end = talk(&mut server, &mut client, asked, answer, |disks| {
                if let Some(why) = disks.wrong() {
                    if pen.leave(format_args!("{why}")) {
                        let _ = speaker.wake();
                    }
                }
            });
            // Whoever waits for an answer is not to wait for the console.
            // SAFETY: a handle of this program, and nothing uses it any more.
            unsafe { t_close(client.0) };
            end
        });
        let done = match served {
            Ok(End::Closed) => Ok(()),
            Ok(End::Broken(why)) => {
                pen.end(format_args!("{why}; both disks are gone until the machine starts again"));
                Err(Error::Hardware)
            }
            Err(h) => {
                pen.end(format_args!("nobody can be waited for: {h}"));
                Err(Error::Hardware)
            }
        };
        // It says what is left, for five seconds at most. Dropped, it would be asked once more.
        let _ = speaker.shutdown();
        core::mem::forget(speaker);
        done
    }
}

/// Bytes both ways, and 9P in them: the first program attaches to that itself, and a read here waits for the next
/// bytes. A service of the kernel's 9P kind would be attached by the open already, and its reads do not wait.
fn post() -> Option<i64> {
    // SAFETY: the names are literals with their own lengths.
    unsafe {
        let srv = t_open(T_WALK_OPEN_FROM_ROOT, b"/srv".as_ptr(), 4, T_OPATH);
        if srv < 0 {
            return None;
        }
        let listener = t_walk_create(srv, b"card".as_ptr(), 4, T_OREAD, T_WALK_CREATE_DMSRVBYTE | T_WALK_CREATE_DMSRVBULK);
        t_close(srv);
        (listener >= 0).then_some(listener)
    }
}

/// Waits for the first program and takes nobody else, then or later. Without one, what the kernel said.
fn first(listener: i64, pen: &mut Pen, speaker: &ServiceWorker<Reader<'static>>) -> Result<Client, i64> {
    loop {
        // SAFETY: system calls on handles of this program, and a record of its own.
        unsafe {
            let h = t_srv_accept(listener);
            if h < 0 {
                return Err(h);
            }
            let mut peer = TSrvPeerInfo::default();
            if t_srv_peer(h, &mut peer) == 0 && peer.alive == 1 && peer.pid == FIRST {
                t_close(listener);
                return Ok(Client(h));
            }
            t_close(h);
            if pen.leave(format_args!("program {} is not served", peer.pid)) {
                let _ = speaker.wake();
            }
        }
    }
}

#[no_mangle]
pub extern "C" fn rs_main() -> i64 {
    run::<CardServer>()
}

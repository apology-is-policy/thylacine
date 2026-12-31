// /cardfs -- the SD card's server (docs/BOARD-STORAGE-DESIGN.md).
//
// Warden-bound ("brcm,bcm2711-emmc2", persistent, never started again). probe takes the controller and the
// card; serve posts /srv/card for the first program, and for it alone, and once. The name stays there as long as
// this program lives, and whoever opens it later waits five seconds for nobody. The first program opens the two
// disks and hands them on, and they live as long as its connection does.
//
// Two words stand behind the grant, from whoever knows the board: the rate of the controller's input clock
// and the voltage of the card's lines (boot::told). Both hold only as long as the Warden lives, which stops this program
// when they do not hold any more. So its stdin is a pipe that the Warden alone can write to and never does: the end of that
// is the Warden's, and then this program ends (`kept`).
//
// From READY on nothing is allocated here, and every page of it is there: this program serves the disk that memory
// may have to be got from (`memory::have_own`, and the other thread is made with its whole stack).
// Sentences go to the console, stdout has the warden's READY line alone. From READY on another thread says them,
// for the console can make who writes to it wait, and both disks would wait with it.

#![no_std]
#![no_main]

use core::fmt;

use cardfs::boot::{behind, last, talk, told, Line, Pen, Reader, Said, Text, Told, DOWN, UNREAD};
use cardfs::card::OnCard;
use cardfs::{Server, MOST};
use libdriver::driver::{map_mmio, run, Clock, Driver, DriverVa, EXIT_SERVE};
use libdriver::resource::BoundResources;
use libdriver::Error;
use libthyla_rs::hardware::Mmio;
use libthyla_rs::io::Write as _;
use libthyla_rs::service_worker::{Control, ServiceWorker};
use libthyla_rs::{
    env, memory, t_burrow_attach, t_close, t_exit_group, t_open, t_poll, t_putstr, t_read, t_srv_accept, t_srv_peer, t_walk_create, t_write, thread, time, TPollFd,
    TSrvPeerInfo, T_OPATH, T_OREAD, T_POLLERR, T_POLLHUP, T_POLLIN, T_POLLOUT, T_WALK_CREATE_DMSRVBULK, T_WALK_CREATE_DMSRVBYTE, T_WALK_OPEN_FROM_ROOT,
};
use sdhci::Regs;

#[global_allocator]
static GLOBAL_ALLOCATOR: libthyla_rs::alloc::ThylaAlloc = libthyla_rs::alloc::ThylaAlloc;

/// The first program, which makes the root.
const FIRST: u32 = 1;

fn say(what: fmt::Arguments) {
    let _ = t_putstr(Text::line(what).as_str());
}

/// More than the server ever has on its stack.
const DEEP: usize = 64 * 1024;

/// The stack of the thread below, which makes two system calls.
const SHALLOW: u64 = 16 * 1024;

/// The thread that waits for the Warden's end, whatever that was, and does nothing else. No sentence, for the console can make
/// who writes to it wait, and until this program is gone it may write to a slot that nobody vouches for.
extern "C" fn kept(_: u64) -> ! {
    // SAFETY: a byte of its own, and then the end of every thread here.
    unsafe {
        t_read(0, [0u8].as_mut_ptr(), 1);
        t_exit_group(EXIT_SERVE)
    }
}

/// Whether somebody keeps this program, and its end will be this one's. Asked before a register is touched.
fn keep() -> bool {
    let mut input = TPollFd { fd: 0, events: T_POLLIN, revents: 0 };
    // SAFETY: a record of its own, and a stack that is the new thread's alone and stays.
    unsafe {
        // Anything to hear now is an end, or no such pipe.
        t_poll(&mut input, 1, 0) == 0 && {
            // Every page of it is there from here on, as such a mapping's always are.
            let stack = t_burrow_attach(SHALLOW);
            stack > 0 && thread::spawn_raw(kept as *const () as u64, stack as u64 + SHALLOW, 0, 0).is_ok()
        }
    }
}

/// Whether somebody would hear of this program's end. Descriptor 3 is not used beyond this question, not even closed: it goes with the
/// last of the threads, when no command can go to the card any more, and that is what it is for (docs/BOARD-CARD-LOSS.md).
fn heard() -> bool {
    let mut end = TPollFd { fd: 3, events: T_POLLOUT, revents: 0 };
    // SAFETY: a record of its own.
    unsafe { t_poll(&mut end, 1, 0) == 1 && end.revents == T_POLLOUT }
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
    clock: Clock,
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
        self.clock.now()
    }
    fn pause(&mut self, ns: u64) {
        let end = self.now().saturating_add(ns);
        // The kernel's own clock goes round once a millisecond.
        if ns >= 1_000_000 {
            let _ = time::sleep(time::Duration::from_nanos(ns));
            self.clock.after_timeout();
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
    /// A write that fails because the line is down has the error that others have too, so the line itself is asked.
    fn says(&mut self) -> i16 {
        let mut line = TPollFd { fd: self.0 as i32, events: 0, revents: 0 };
        // SAFETY: a record of its own.
        if unsafe { t_poll(&mut line, 1, 0) } == 1 { line.revents } else { 0 }
    }
}

const _: () = assert!(DOWN == T_POLLHUP | T_POLLERR && UNREAD == T_POLLIN);

struct CardServer(OnCard<Window>);

impl Driver for CardServer {
    fn probe(res: &BoundResources) -> Result<Self, Error> {
        let args = env::args();
        let words = [args.get_str(2), args.get_str(3), args.get_str(4)];
        let words = if (4..=5).contains(&args.len()) { &words[..args.len() - 2] } else { &[] };
        let Told { input, read_only, notice } = told(words).map_err(|why| {
            say(format_args!("{why}"));
            Error::BadField
        })?;
        let &(base, len) = res.mmio.first().ok_or(Error::NoSuchResource)?;
        if len < 0x100 {
            return Err(Error::NoSuchResource);
        }
        if !keep() {
            say(format_args!("nobody keeps this program: its input is no open pipe, or there is no thread to wait for its end"));
            return Err(Error::BadField);
        }
        if notice && !heard() {
            say(format_args!("nobody would hear of this program's end: descriptor 3 is no pipe that somebody reads"));
            return Err(Error::BadField);
        }
        let clock = Clock::start()?;
        let mmio = map_mmio(res, 0, &mut DriverVa::new())?;
        let window = Window { clock, mmio, at: (base & 0xfff) as usize };
        let began = time::ordered_monotonic_ns();
        let mut disks = OnCard::start(window, input, read_only).map_err(|why| {
            say(format_args!("the controller at {base:#x}: {why}"));
            Error::Hardware
        })?;
        let took = time::ordered_monotonic_ns().saturating_sub(began);
        disks.found(say);
        say(format_args!("card start {} ms", took.div_ceil(1_000_000)));
        Ok(CardServer(disks))
    }

    fn serve(self, _res: &BoundResources) -> Result<(), Error> {
        static mut ASKED: [u8; MOST] = [0; MOST];
        static mut ANSWER: [u8; MOST] = [0; MOST];
        static mut SAID: Said = Said::new();
        // The kernel gives a page when it is touched first, and ends a program for which it has none.
        if !memory::have_own(DEEP, 0) {
            say(format_args!("no room for the memory that this program needs"));
            return Err(Error::Hardware);
        }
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
                if behind(disks, &mut pen) {
                    let _ = speaker.wake();
                }
            });
            // Whoever waits for an answer is not to wait for the console.
            // SAFETY: a handle of this program, and nothing uses it any more.
            unsafe { t_close(client.0) };
            end
        });
        let good = last(served, server.disks(), pen);
        // It says what is left, for five seconds at most. Dropped, it would be asked once more.
        let _ = speaker.shutdown();
        core::mem::forget(speaker);
        if good { Ok(()) } else { Err(Error::Hardware) }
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

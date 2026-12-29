// /bin/board-owner -- the board's owner (docs/BOARD-STORAGE-DESIGN.md section 11).
//
// Warden-bound ("brcm,bcm2835-mbox", persistent, never started again), and only when a card is to be used. It asks the
// firmware of a Raspberry Pi for the voltage and the clock of the card's slot, over the mailbox that nobody else gets, and vouches
// for them as long as it lives. The controller's page is not in its grant: it cannot touch a card.
//
// Stdout has READY and one SAME for each `?` on stdin, and its end takes the word for the slot back. Descriptor 3 has the
// record (usr/lib/emc1). Sentences go to the console.

#![no_std]
#![no_main]

use core::fmt::{self, Write as _};

use board_owner::{for_the_firmware, own, task, Event, Task, World};
use emc1::SIZE;
use libdriver::driver::{alloc_dma, map_mmio, run, Clock, Driver, DriverVa};
use libdriver::resource::BoundResources;
use libdriver::Error;
use libthyla_rs::hardware::{Dma, Mmio};
use libthyla_rs::{
    dma_rmb, dma_wmb, env, memory, t_close, t_open, t_poll, t_putstr, t_read, t_write, time, TPollFd, T_OREAD, T_POLLIN, T_WALK_OPEN_FROM_ROOT,
};
use vcmail::{Channel, Mail};

#[global_allocator]
static GLOBAL_ALLOCATOR: libthyla_rs::alloc::ThylaAlloc = libthyla_rs::alloc::ThylaAlloc;

const PAGE: usize = 4096;
/// More than this program ever has on its stack.
const DEEP: usize = 32 * 1024;
const RECORD: i64 = 3;

struct Text {
    bytes: [u8; 240],
    len: usize,
}

impl fmt::Write for Text {
    /// What does not fit is left out.
    fn write_str(&mut self, s: &str) -> fmt::Result {
        for c in s.chars() {
            let mut one = [0; 4];
            let one = c.encode_utf8(&mut one).as_bytes();
            if self.len + one.len() > self.bytes.len() - 1 {
                return Err(fmt::Error);
            }
            self.bytes[self.len..self.len + one.len()].copy_from_slice(one);
            self.len += one.len();
        }
        Ok(())
    }
}

fn say(what: fmt::Arguments) {
    let mut text = Text { bytes: [0; 240], len: 0 };
    let _ = write!(text, "board-owner: {what}");
    text.bytes[text.len] = b'\n';
    if let Ok(line) = core::str::from_utf8(&text.bytes[..=text.len]) {
        let _ = t_putstr(line);
    }
}

struct Box<'a> {
    clock: &'a Clock,
    registers: Mmio,
    /// Where the mailbox starts in the page that is mapped.
    at: usize,
    page: Dma,
}

impl Mail for Box<'_> {
    fn get(&mut self, at: u32) -> u32 {
        self.registers.read_u32(self.at + at as usize)
    }
    fn set(&mut self, at: u32, value: u32) {
        self.registers.write_u32(self.at + at as usize, value)
    }
    fn load(&mut self, word: usize) -> u32 {
        self.page.read_u32(4 * word)
    }
    fn store(&mut self, word: usize, value: u32) {
        self.page.write_u32(4 * word, value)
    }
    fn handed_over(&mut self) {
        dma_wmb()
    }
    fn taken_back(&mut self) {
        dma_rmb()
    }
    fn now(&mut self) -> u64 {
        self.clock.now()
    }
    fn pause(&mut self, ns: u64) {
        let end = self.clock.now().saturating_add(ns);
        while self.clock.now() < end {
            core::hint::spin_loop();
        }
    }
}

fn write_all(fd: i64, bytes: &[u8]) -> bool {
    let mut at = 0;
    while at < bytes.len() {
        // SAFETY: the pointer and the length are the rest of the slice's.
        let n = unsafe { t_write(fd, bytes[at..].as_ptr(), bytes.len() - at) };
        if n <= 0 {
            return false;
        }
        at += n as usize;
    }
    true
}

struct Warden<'a>(Task, &'a Clock);

impl World for Warden<'_> {
    fn now(&mut self) -> u64 {
        self.1.now()
    }
    fn wait(&mut self, until: u64) -> Event {
        loop {
            let left = until.saturating_sub(self.1.now());
            if self.0 == Task::AskOnly {
                if left > 0 {
                    let _ = time::sleep(time::Duration::from_nanos(left));
                    self.1.after_timeout();
                }
                return Event::Time;
            }
            let mut input = TPollFd { fd: 0, events: T_POLLIN, revents: 0 };
            // SAFETY: one record of its own.
            let n = unsafe { t_poll(&mut input, 1, left.div_ceil(1_000_000).min(1_000) as i32) };
            if n < 0 {
                return Event::Gone;
            }
            if n > 0 {
                let mut one = [0];
                // SAFETY: the pointer and the length are the array's.
                let got = unsafe { t_read(0, one.as_mut_ptr(), 1) };
                return if got == 1 && one[0] == b'?' { Event::Asked } else { Event::Gone };
            }
            if left == 0 || self.1.after_timeout() >= until {
                return Event::Time;
            }
        }
    }
    fn record(&mut self, bytes: &[u8; SIZE]) -> bool {
        // SAFETY: a handle that this program was born with, and nothing uses it any more.
        write_all(RECORD, bytes) && unsafe { t_close(RECORD) } == 0
    }
    fn ready(&mut self) -> bool {
        write_all(1, b"READY\n")
    }
    fn same(&mut self) -> bool {
        write_all(1, b"SAME\n")
    }
    fn take_back(&mut self) {
        // SAFETY: only `Task::Record` has a word to take back, and it was born with both handles. The second may be gone already.
        unsafe {
            t_close(1);
            t_close(RECORD);
        }
    }
    fn say(&mut self, what: fmt::Arguments) {
        say(what)
    }
}

/// A property of the machine's tree, whole, or nothing.
fn property<'a>(path: &str, into: &'a mut [u8]) -> Option<&'a [u8]> {
    // SAFETY: each pointer and length are those of a slice that is there.
    unsafe {
        let fd = t_open(T_WALK_OPEN_FROM_ROOT, path.as_ptr(), path.len(), T_OREAD);
        if fd < 0 {
            return None;
        }
        let mut len = 0;
        let whole = loop {
            let n = t_read(fd, into[len..].as_mut_ptr(), into.len() - len);
            if n <= 0 {
                break n == 0;
            }
            len += n as usize;
            if len == into.len() {
                break false; // more than anybody expects here
            }
        };
        t_close(fd);
        whole.then_some(&into[..len])
    }
}

fn one_cell(path: &str, is: u32) -> bool {
    property(path, &mut [0; 8]).is_some_and(|b| b == is.to_be_bytes())
}

struct Owner {
    task: Task,
    clock: Clock,
    registers: Mmio,
    at: usize,
    page: Dma,
    theirs: u32,
}

impl Driver for Owner {
    fn probe(res: &BoundResources) -> Result<Self, Error> {
        let args = env::args();
        let words = [args.get_str(2)];
        let task = (args.len() == 3).then(|| task(&words)).flatten().ok_or_else(|| {
            say(format_args!("one word is wanted behind the grant: ask-only or record=3"));
            Error::BadField
        })?;
        let &(base, len) = res.mmio.first().ok_or(Error::NoSuchResource)?;
        if len < 0x40 {
            return Err(Error::NoSuchResource);
        }
        let clock = Clock::start()?;
        let mut va = DriverVa::new();
        let registers = map_mmio(res, 0, &mut va)?;
        let page = alloc_dma(res, PAGE, &mut va)?;
        let mut room = [0; 257];
        let cells = one_cell("/hw/#address-cells", 2) && one_cell("/hw/soc/#address-cells", 1) && one_cell("/hw/soc/#size-cells", 1);
        let theirs = property("/hw/soc/dma-ranges", &mut room).filter(|_| cells).and_then(|p| for_the_firmware(p, page.paddr(), PAGE as u64));
        let theirs = theirs.ok_or_else(|| {
            say(format_args!("the tree does not say where the firmware finds the page at {:#x}", page.paddr()));
            Error::Hardware
        })?;
        Ok(Owner { task, clock, registers, at: (base & 0xfff) as usize, page, theirs })
    }

    fn serve(self, _res: &BoundResources) -> Result<(), Error> {
        // From here on nothing is allocated and every page is there: the card's server lives no longer than this program.
        if !memory::have_own(DEEP, 0) {
            say(format_args!("no room for the memory that this program needs"));
            return Err(Error::Hardware);
        }
        // The channel and the request loop alternate on this thread. A
        // rollback between them must be visible to the next reader.
        let Owner { task, clock, registers, at, page, theirs } = self;
        let io = Box { registers, at, page, clock: &clock };
        let mut mail = Channel::new(io, theirs, PAGE / 4).map_err(|_| Error::Hardware)?;
        let good = own(task, &mut mail, &mut Warden(task, &clock));
        if good { Ok(()) } else { Err(Error::Hardware) }
    }
}

#[no_mangle]
pub extern "C" fn rs_main() -> i64 {
    run::<Owner>()
}

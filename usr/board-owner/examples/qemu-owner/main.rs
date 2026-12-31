// QEMU ONLY. An owner of the board over a firmware that is made up, so that the emulated board can go the whole way of a card that
// is vouched for, and lose the word in the middle of it. It says of no slot that it is safe. Never in an image for a board.
//
// Everything above the mailbox's registers is /bin/board-owner's own. It gets no hardware, and ends when it is given some.
//
// `board-owner fill-log`, which anybody may type, only fills what the kernel keeps of the log while a trusted panel stands open. Until
// that is full a line of the log waits for nobody, and a Warden or an owner that says something before it acts would not be seen.
// `board-owner save-often FILE` writes to FILE and has it saved, twice a second until that fails. So the card is written all the time,
// and its last write tells when the card's server ended. The disk by itself saves some five seconds apart.

#![no_std]
#![no_main]

mod firmware;

use board_owner::machine::{property, say, Warden, DEEP};
use board_owner::{own, own_pool, task, Task};
use firmware::{Held, MadeUp, Scenario, Then, Time, PAGE};
use libdriver::driver::{run, Clock, Driver};
use libdriver::resource::BoundResources;
use libdriver::Error;
use libthyla_rs::fs::File;
use libthyla_rs::io::Write;
use libthyla_rs::{env, memory, t_putstr, time};
use vcmail::Channel;

#[global_allocator]
static GLOBAL_ALLOCATOR: libthyla_rs::alloc::ThylaAlloc = libthyla_rs::alloc::ThylaAlloc;

struct Real<'a>(&'a Clock);

impl Time for Real<'_> {
    fn now(&mut self) -> u64 {
        self.0.now()
    }
    fn pause(&mut self, ns: u64) {
        let _ = time::sleep(time::Duration::from_nanos(ns));
        self.0.after_timeout();
    }
    fn tell(&mut self, what: &str) {
        say(format_args!("QEMU ONLY: {what} from now on"));
    }
    fn stand_still(&mut self) -> ! {
        loop {
            let _ = time::sleep(time::Duration::from_nanos(u32::MAX as u64));
        }
    }
}

struct Rehearsal {
    clock: Clock,
    scenario: Scenario,
    pool: bool,
}

impl Driver for Rehearsal {
    fn probe(res: &BoundResources) -> Result<Self, Error> {
        if !res.mmio.is_empty() || !res.irq.is_empty() || res.dma_max != 0 || res.pci.is_some() {
            say(format_args!("QEMU ONLY, and it has a grant: this is a board, or a wrong Warden"));
            return Err(Error::BadField);
        }
        let args = env::args();
        let pool = args.get_str(2) == Some("pool-record=3");
        if args.len() != 3 || (!pool && task(&[args.get_str(2)]) != Some(Task::Record)) {
            say(format_args!("QEMU ONLY: one word is wanted behind the grant, record=3 or pool-record=3"));
            return Err(Error::BadField);
        }
        let mut room = [0; 64];
        let scenario = property("/hw/chosen/thylacine,owner-scenario", &mut room).and_then(|p| Scenario::read(p)).filter(|s| pool || !matches!(s.0, Some((_, Then::Faster)))).ok_or_else(|| {
            say(format_args!("QEMU ONLY: /chosen/thylacine,owner-scenario wants good, or one of high, unsaid, refused, silent, stuck, still, slow, late, and for a pool faster, with -after=N, -at=N or -into=N"));
            Error::BadField
        })?;
        Ok(Rehearsal { clock: Clock::start()?, scenario, pool })
    }

    fn serve(self, _res: &BoundResources) -> Result<(), Error> {
        let Rehearsal { clock, scenario, pool } = self;
        let warden = Warden::new(Task::Record, &clock).ok_or(Error::Hardware)?;
        if !memory::have_own(DEEP, 0) {
            say(format_args!("no room for the memory that this program needs"));
            return Err(Error::Hardware);
        }
        say(format_args!("QEMU ONLY: the firmware is made up, {scenario:?}"));
        let firmware = MadeUp::new(scenario, Real(&clock));
        let mut mail = Channel::new(firmware, PAGE, MadeUp::<Real>::WORDS).map_err(|_| Error::Hardware)?;
        // The Warden gives an owner a second for its sentences once it has taken its word back.
        let wait = || {
            let _ = time::sleep(time::Duration::from_nanos(500_000_000));
        };
        let slow = matches!(scenario.0, Some((_, Then::Slow)));
        let mut warden = Held { warden, wait: slow.then_some(wait), back: false };
        let good = if pool { own_pool(&mut mail, &mut warden) } else { own(Task::Record, &mut mail, &mut warden) };
        if good { Ok(()) } else { Err(Error::Hardware) }
    }
}

/// Lines shorter than any that a Warden or an owner says, and more of them than the kernel keeps (kernel/cons.c, `CONS_HELD_SIZE`).
fn fill_the_log() -> i64 {
    let mut line = *b"fill 000 ..............\n";
    for n in 0..400u32 {
        for (at, tens) in [(5, 100), (6, 10), (7, 1)] {
            line[at] = b'0' + (n / tens % 10) as u8;
        }
        let _ = t_putstr(core::str::from_utf8(&line).unwrap_or_default());
    }
    0
}

fn save_often(path: &str) -> i64 {
    let Ok(mut file) = File::create(path) else { return 1 };
    while file.write_all(b"saved\n").and_then(|()| file.sync_all()).is_ok() {
        let _ = time::sleep(time::Duration::from_nanos(500_000_000));
    }
    1
}

#[no_mangle]
pub extern "C" fn rs_main() -> i64 {
    let args = env::args();
    if let (3, Some("save-often"), Some(path)) = (args.len(), args.get_str(1), args.get_str(2)) {
        return save_often(path);
    }
    if args.len() == 2 && args.get_str(1) == Some("fill-log") {
        return fill_the_log();
    }
    run::<Rehearsal>()
}

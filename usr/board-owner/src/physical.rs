// Shared mailbox driver. Each executable fixes its protocol at link time.
use board_owner::machine::{property, say, Warden, DEEP};
use board_owner::{for_the_firmware, own, task, Task};
use libdriver::driver::{alloc_dma, map_mmio, run, Clock, Driver, DriverVa};
use libdriver::resource::BoundResources;
use libdriver::Error;
use libthyla_rs::hardware::{Dma, Mmio};
use libthyla_rs::{dma_rmb, dma_wmb, env, memory};
use vcmail::{Channel, Mail};

#[global_allocator]
static GLOBAL_ALLOCATOR: libthyla_rs::alloc::ThylaAlloc = libthyla_rs::alloc::ThylaAlloc;

const PAGE: usize = 4096;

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

fn one_cell(path: &str, is: u32) -> bool {
    property(path, &mut [0; 8]).is_some_and(|b| b == is.to_be_bytes())
}

struct Owner<const WRITE_TEST: bool> {
    task: Task,
    clock: Clock,
    registers: Mmio,
    at: usize,
    page: Dma,
    theirs: u32,
}

impl<const WRITE_TEST: bool> Driver for Owner<WRITE_TEST> {
    fn probe(res: &BoundResources) -> Result<Self, Error> {
        let args = env::args();
        let words = [args.get_str(2)];
        let parse = if WRITE_TEST { board_owner::write_task } else { task };
        let task = (args.len() == 3).then(|| parse(&words)).flatten().ok_or_else(|| {
            let wanted = if WRITE_TEST { "pool-record=3" } else { "ask-only or record=3" };
            say(format_args!("one word is wanted behind the grant: {}", wanted));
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
        let Owner { task, clock, registers, at, page, theirs } = self;
        let mut warden = Warden::new(task, &clock).ok_or_else(|| {
            say(format_args!("no thread for what there will be to say"));
            Error::Hardware
        })?;
        // From here on nothing is allocated and every page is there: the card's server lives no longer than this program.
        if !memory::have_own(DEEP, 0) {
            say(format_args!("no room for the memory that this program needs"));
            return Err(Error::Hardware);
        }
        // The channel and the request loop alternate on this thread. A
        // rollback between them must be visible to the next reader.
        let io = Box { registers, at, page, clock: &clock };
        let mut mail = Channel::new(io, theirs, PAGE / 4).map_err(|_| Error::Hardware)?;
        let good = if WRITE_TEST {
            board_owner::own_pool(&mut mail, &mut warden)
        } else {
            own(task, &mut mail, &mut warden)
        };
        if good { Ok(()) } else { Err(Error::Hardware) }
    }
}

pub(super) fn start<const WRITE_TEST: bool>() -> i64 {
    run::<Owner<WRITE_TEST>>()
}

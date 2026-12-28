// /power-key -- the power button (docs/POWER-DESIGN.md section 7).
//
// Warden-bound ("arm,pl061", persistent). probe finds out from the device tree whether a line
// of the granted controller is the power button; where none is, the machine has no use for this
// binding, and it ends. serve keeps /ctl/power open for writing, which tells the kernel that
// somebody carries a shutdown through, and waits for a press or for a shutdown that a shell
// began. Either way it carries it through itself (fshalt::carry): a driver starts no process.
//
// On a board whose button nobody can read yet the warden starts it as "thylacine,shutdown", for no
// node of the tree and with no hardware at all: then it does the same without a button.
//
// An interrupt handle cannot be polled, so a thread waits for the interrupt and writes a byte to a
// pipe, which fshalt::device polls beside the file. It has a thread of its own for the file server.
//
// Diagnostics go to the console (t_putstr); stdout carries exactly the warden's READY line.

#![no_std]
#![no_main]

extern crate alloc;

#[global_allocator]
static GLOBAL_ALLOCATOR: libthyla_rs::alloc::ThylaAlloc = libthyla_rs::alloc::ThylaAlloc;

macro_rules! say {
    ($($a:tt)*) => {{
        let mut s = alloc::format!($($a)*);
        s.push('\n');
        let _ = libthyla_rs::t_putstr(&s);
    }};
}

use alloc::boxed::Box;
use alloc::string::String;
use alloc::vec::Vec;

use libdriver::driver::{claim_irq, map_mmio, run, Driver, DriverVa, EXIT_SERVE};
use libdriver::dtb::{parse_compatible, parse_reg, ARM64_ADDR_CELLS, ARM64_SIZE_CELLS};
use libdriver::manifest::SERVES_NONE;
use libdriver::resource::BoundResources;
use libdriver::Error;
use libthyla_rs::fs::{self, File, OpenOptions};
use libthyla_rs::hardware::{Irq, Mmio};
use libthyla_rs::io::{Read, Write};
use libthyla_rs::process::pipe;
use libthyla_rs::{t_burrow_attach, t_exit_group, thread};

use fshalt::{carry::serve, device::Here};
use power_key::{button, cell, Button, Latch, Regs};

const HW: &str = "/hw";
const POWER: &str = "/ctl/power";
const IRQ_STACK: u64 = 16 * 1024;
/// What the warden calls it where it keeps a shutdown without a button.
const NO_BUTTON: &str = "thylacine,shutdown";

struct Window {
    mmio: Mmio,
    /// Where the controller starts in the pages that are mapped.
    at: usize,
}

impl Regs for Window {
    fn read(&self, reg: usize) -> u32 {
        self.mmio.read_u32(self.at + reg)
    }
    fn write(&self, reg: usize, value: u32) {
        self.mmio.write_u32(self.at + reg, value)
    }
}

fn prop(node: &str, name: &str) -> Vec<u8> {
    let mut buf = Vec::new();
    match File::open(alloc::format!("{node}/{name}").as_str()) {
        Ok(mut f) => match f.read_to_end(&mut buf) {
            Ok(_) => buf,
            Err(_) => Vec::new(),
        },
        Err(_) => buf,
    }
}

/// The directories below one of /hw's, by path.
fn children(node: &str) -> Vec<String> {
    let Ok(dir) = fs::read_dir(node) else {
        return Vec::new();
    };
    dir.flatten()
        .filter(|e| e.is_dir())
        .map(|e| alloc::format!("{node}/{}", e.file_name()))
        .collect()
}

/// The power button on the controller whose registers start at `base`.
fn find_button(base: u64) -> Option<Button> {
    let nodes = children(HW);
    let is = |node: &String, what: &str| {
        parse_compatible(&prop(node, "compatible"))
            .iter()
            .any(|c| c == what)
    };
    let controller = nodes.iter().find(|n| {
        is(n, "arm,pl061")
            && parse_reg(&prop(n, "reg"), ARM64_ADDR_CELLS, ARM64_SIZE_CELLS)
                .first()
                .is_some_and(|r| r.0 == base)
    })?;
    let phandle = cell(&prop(controller, "phandle"))?;
    nodes
        .iter()
        .filter(|n| is(n, "gpio-keys"))
        .flat_map(|n| children(n))
        .find_map(|key| button(&prop(&key, "linux,code"), &prop(&key, "gpios"), phandle))
}

struct Bound {
    latch: Latch<Window>,
    irq: Irq,
}

enum PowerKey {
    /// This controller has no power button.
    Nothing,
    Button(Bound),
    /// It was started for a machine without one.
    Without,
}

impl Driver for PowerKey {
    fn probe(res: &BoundResources) -> Result<Self, Error> {
        if res.compatible == NO_BUTTON {
            let nothing = res.mmio.is_empty()
                && res.irq.is_empty()
                && res.dma_max == 0
                && res.pci.is_none()
                && res.pci_extra.is_empty();
            if !nothing || res.serves != SERVES_NONE {
                say!("power-key: a machine without a button, and it was given hardware or a name");
                return Err(Error::BadField);
            }
            return Ok(PowerKey::Without);
        }
        let (base, _) = *res.mmio.first().ok_or(Error::NoSuchResource)?;
        let Some(button) = find_button(base) else {
            say!(
                "power-key: no line of the controller at {:#x} is a power button",
                base
            );
            return Ok(PowerKey::Nothing);
        };
        let mut va = DriverVa::new();
        let mmio = map_mmio(res, 0, &mut va)?;
        // The line is claimed before its interrupt is turned on at the controller: a press that
        // is latched already then makes an edge that the claim sees.
        let irq = claim_irq(res, 0)?;
        say!(
            "power-key: the power button is line {} of the controller at {:#x}, active {}",
            button.line,
            base,
            if button.active_low { "low" } else { "high" }
        );
        let latch = Latch::arm(
            Window {
                mmio,
                at: (base & 0xFFF) as usize,
            },
            button,
        );
        Ok(PowerKey::Button(Bound { latch, irq }))
    }

    fn serve(self, _res: &BoundResources) -> Result<(), Error> {
        let bound = match self {
            PowerKey::Nothing => return Ok(()),
            PowerKey::Button(bound) => Some(bound),
            PowerKey::Without => None,
        };
        let power = OpenOptions::new()
            .read(true)
            .write(true)
            .open(POWER)
            .map_err(|e| {
                say!("power-key: {} does not open: {:?}", POWER, e);
                Error::Hardware
            })?;
        let (bell, watched) = match bound {
            Some(bound) => {
                let (bell, ringer) = pipe().map_err(|_| Error::Hardware)?;
                (Some(bell), Some((bound, ringer)))
            }
            None => (None, None),
        };
        let mut here = Here::new(power, bell).map_err(|_| Error::Hardware)?;
        if let Some((bound, ringer)) = watched {
            watch(bound, ringer)?;
        }
        if libthyla_rs::io::stdout().write_all(b"READY\n").is_err() {
            say!("power-key: readiness line not written");
        }

        match serve(&mut here) {
            Ok(()) => Ok(()),
            Err(e) => {
                say!(
                    "power-key: a shutdown cannot be waited for at {}: {}",
                    POWER,
                    e
                );
                Err(Error::Hardware)
            }
        }
    }
}

struct Watch {
    bound: Bound,
    bell: File,
}

/// Start the thread that waits for the interrupt.
fn watch(bound: Bound, bell: File) -> Result<(), Error> {
    let watch = Box::leak(Box::new(Watch { bound, bell }));
    // SAFETY: SVC wrapper; the kernel picks the address.
    let stack = unsafe { t_burrow_attach(IRQ_STACK) };
    if stack < 0 {
        return Err(Error::Hardware);
    }
    // SAFETY: the stack is this thread's alone and never unmapped, the leaked Watch is reached
    // through no other pointer from here on, and the entry never returns.
    unsafe {
        thread::spawn_raw(
            watch_entry as *const () as u64,
            stack as u64 + IRQ_STACK,
            watch as *mut Watch as u64,
            0,
        )
    }
    .map_err(|_| Error::Hardware)?;
    Ok(())
}

extern "C" fn watch_entry(arg: u64) -> ! {
    // SAFETY: the Watch leaked in watch(), this thread's alone.
    let w: &mut Watch = unsafe { &mut *(arg as *mut Watch) };
    loop {
        // Until none is latched: the controller's line is low then, and the next press raises it.
        while w.bound.latch.pressed() {
            if w.bell.write_all(&[1]).is_err() {
                fail("the pipe is gone");
            }
        }
        if w.bound.irq.wait().is_err() {
            fail("the interrupt cannot be waited for");
        }
    }
}

/// End the driver, so that the warden starts another.
fn fail(why: &str) -> ! {
    say!("power-key: {}", why);
    // SAFETY: ends the whole process; nothing is left to clean up.
    unsafe { t_exit_group(EXIT_SERVE) }
}

#[no_mangle]
pub extern "C" fn rs_main() -> i64 {
    run::<PowerKey>()
}

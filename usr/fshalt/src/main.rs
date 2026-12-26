// /fshalt -- begins the end of the machine (docs/POWER-DESIGN.md section 5).
//
//   fshalt [-r]    end the sessions, save everything, switch off; -r starts the machine anew
//
// It writes one word to /ctl/power and is ended with its own session. The power button's driver has
// the file open, sees that a shutdown has begun, and carries it through with this crate's library.

#![no_std]
#![no_main]

#[global_allocator]
static GLOBAL_ALLOCATOR: libthyla_rs::alloc::ThylaAlloc = libthyla_rs::alloc::ThylaAlloc;

use fshalt::{job, End, Job};
use libthyla_rs::err::Error;
use libthyla_rs::fs::OpenOptions;
use libthyla_rs::io::Write;
use libthyla_rs::{env, eprintln, println};

const POWER: &str = "/ctl/power";

const USAGE: &str = "\
usage: fshalt [-r]
  Ends every login session, saves everything, and switches the machine off.
  Unsaved work in running programs is lost, as at a logout.
  -r    start the machine again instead
It needs the right to end the machine: run it under `imperium power`.";

#[no_mangle]
pub extern "C" fn rs_main() -> i64 {
    match job(env::args().skip(1)) {
        Some(Job::Ask(end)) => ask(end),
        Some(Job::Help) => {
            println!("{}", USAGE);
            0
        }
        None => {
            eprintln!("{}", USAGE);
            2
        }
    }
}

fn ask(end: End) -> i64 {
    let asked = OpenOptions::new()
        .write(true)
        .open(POWER)
        .and_then(|mut f| f.write_all(end.hangup()));
    match asked {
        // The hangup ends this process with its session, if it is in one.
        Ok(()) => 0,
        Err(Error::PermissionDenied) => {
            eprintln!("fshalt: permission denied: run it under `imperium power`");
            1
        }
        Err(Error::Unsupported) => {
            eprintln!("fshalt: the power button's driver is not running, so nothing would switch this machine off");
            1
        }
        Err(Error::WouldBlock) => {
            eprintln!("fshalt: the machine is still starting; try again when it is up");
            1
        }
        Err(e) => {
            eprintln!("fshalt: {}: {}", POWER, e);
            1
        }
    }
}

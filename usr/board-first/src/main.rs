// /bin/joey of an image that only looks at a board (docs/BOARD-STORAGE-DESIGN.md section 11, step 1). What it does is in
// lib.rs. The Warden gets the right to make handles on devices, and none of the others that this program has.

#![no_std]
#![no_main]

use core::fmt::{self, Write as _};

use board_first::{once, Seen, World, SECOND};
use libthyla_rs::process::{Child, Command, Stdio};
use libthyla_rs::time::{monotonic_ns, sleep, Duration};
use libthyla_rs::{t_putstr, T_CAP_HW_CREATE};

#[global_allocator]
static GLOBAL_ALLOCATOR: libthyla_rs::alloc::ThylaAlloc = libthyla_rs::alloc::ThylaAlloc;

struct Console;

impl fmt::Write for Console {
    fn write_str(&mut self, s: &str) -> fmt::Result {
        let _ = t_putstr(s);
        Ok(())
    }
}

struct Machine(Option<Child>);

impl World for Machine {
    fn start(&mut self) -> bool {
        let mut warden = Command::new("/bin/warden");
        warden.stdin(Stdio::Null).stdout(Stdio::Null).stderr(Stdio::Null).caps(T_CAP_HW_CREATE);
        self.0 = warden.spawn().ok();
        self.0.is_some()
    }
    fn look(&mut self) -> Seen {
        match self.0.as_mut().map(Child::try_wait) {
            Some(Ok(None)) => Seen::Runs,
            Some(Ok(Some(status))) => Seen::Ended(status.raw()),
            _ => Seen::Lost,
        }
    }
    fn now(&mut self) -> u64 {
        monotonic_ns()
    }
    fn pause(&mut self) {
        let _ = sleep(Duration::from_millis(100));
    }
    fn say(&mut self, what: fmt::Arguments) {
        let _ = writeln!(Console, "board-first: {what}");
    }
}

#[no_mangle]
pub extern "C" fn rs_main() -> i64 {
    once(&mut Machine(None));
    // The kernel ends the machine with its first program, and the console would lose what it has not sent yet.
    loop {
        let _ = sleep(Duration::from_nanos(3600 * SECOND));
    }
}

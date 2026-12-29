// /bin/card-notice -- tells the person at the text console that both disks on the card are gone (docs/BOARD-CARD-LOSS.md).
//
// The first program starts it from the initial RAM image when the boot is over, and only on a machine that has both disks on its
// card. Its stdin is the reader of the pipe that tells it, its stdout the console for writing alone. It has no other right, and
// nothing waits for it: a console that is held makes this program wait and nobody else.

#![no_std]
#![no_main]

use card_notice::{seen, watch, Seen, World};
use libthyla_rs::{t_poll, t_putstr, t_read, t_write, TPollFd, T_POLLHUP, T_POLLIN};

#[global_allocator]
static GLOBAL_ALLOCATOR: libthyla_rs::alloc::ThylaAlloc = libthyla_rs::alloc::ThylaAlloc;

struct Machine;

impl World for Machine {
    fn wait(&mut self) -> Seen {
        let mut pipe = TPollFd { fd: 0, events: T_POLLIN, revents: 0 };
        // SAFETY: one record of its own.
        let ready = unsafe { t_poll(&mut pipe, 1, -1) };
        match seen(ready, pipe.revents, T_POLLHUP) {
            // SAFETY: a byte of its own.
            Seen::Over if unsafe { t_read(0, [0u8].as_mut_ptr(), 1) } != 0 => Seen::Wrong,
            seen => seen,
        }
    }
    fn tell(&mut self, line: &str) -> bool {
        // SAFETY: the pointer and the length are the line's.
        unsafe { t_write(1, line.as_ptr(), line.len()) == line.len() as i64 }
    }
    fn log(&mut self, why: &str) {
        // Both sentences are short, and a line of the log has to be one call.
        let mut line = [0u8; 128];
        let mut n = 0;
        for b in "card-notice: ".bytes().chain(why.bytes()).chain([b'\n']).take(line.len()) {
            line[n] = b;
            n += 1;
        }
        let _ = t_putstr(core::str::from_utf8(&line[..n]).unwrap_or("card-notice: broken\n"));
    }
}

#[no_mangle]
pub extern "C" fn rs_main() -> i64 {
    watch(&mut Machine)
}

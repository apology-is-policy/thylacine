// The Warden's side of the owner in a guest: its two pipes, its record and the console. /bin/board-owner and the made-up owner for
// QEMU (examples/qemu-owner) have it in common, so that a rehearsal runs this one and not a likeness.

use core::fmt::{self, Write as _};

use emc1::SIZE;
use libdriver::driver::Clock;
use libthyla_rs::{t_close, t_open, t_poll, t_putstr, t_read, t_write, time, TPollFd, T_OREAD, T_POLLIN, T_WALK_OPEN_FROM_ROOT};

use crate::{Event, Task, World};

/// More than an owner ever has on its stack.
pub const DEEP: usize = 32 * 1024;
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

pub fn say(what: fmt::Arguments) {
    let mut text = Text { bytes: [0; 240], len: 0 };
    let _ = write!(text, "board-owner: {what}");
    text.bytes[text.len] = b'\n';
    if let Ok(line) = core::str::from_utf8(&text.bytes[..=text.len]) {
        let _ = t_putstr(line);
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

pub struct Warden<'a>(pub Task, pub &'a Clock);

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
pub fn property<'a>(path: &str, into: &'a mut [u8]) -> Option<&'a [u8]> {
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
